package io.tinydb.server;

import io.tinydb.nativebridge.CellValue;
import io.tinydb.nativebridge.QueryResponse;
import io.tinydb.nativebridge.TinyDBEngine;
import io.tinydb.nativebridge.TinyDBNativeException;
import io.tinydb.nativebridge.TinyDBSession;
import io.tinydb.protocol.ErrorCodes;
import io.tinydb.protocol.Frame;
import io.tinydb.protocol.FrameCodec;
import io.tinydb.protocol.ProtocolCodec;
import io.tinydb.protocol.ProtocolException;
import io.tinydb.protocol.ProtocolMessage;
import io.tinydb.protocol.WireValue;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Semaphore;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.locks.ReentrantReadWriteLock;
import java.util.stream.Stream;

/**
 * Virtual-thread TCP server exposing a {@link TinyDBEngine} over the TinyDB binary wire protocol.
 */
public final class TinyDBServer implements AutoCloseable {

    private static final int BACKLOG = 128;

    private final ServerConfig config;
    private final Path libraryPath;
    private final ReentrantReadWriteLock engineLock = new ReentrantReadWriteLock(true);
    private volatile TinyDBEngine engine;
    private volatile Path activeDbPath;
    private volatile boolean activeDbTemporary;
    private volatile long activeDbMtimeMs;
    private final ServerSocket serverSocket;
    private final ExecutorService sessionExecutor;
    private final Semaphore connectionLimiter;
    private final Set<Socket> activeSockets = ConcurrentHashMap.newKeySet();
    private final Set<TinyDBSession> activeSessions = ConcurrentHashMap.newKeySet();
    private final AtomicBoolean started = new AtomicBoolean(false);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private volatile Thread acceptThread;

    private TinyDBServer(ServerConfig config, TinyDBEngine engine, Path dbPath, Path libraryPath) throws IOException {
        this.config = Objects.requireNonNull(config, "config must not be null");
        this.engine = Objects.requireNonNull(engine, "engine must not be null");
        this.activeDbPath = dbPath.toAbsolutePath().normalize();
        this.activeDbTemporary = false;
        this.activeDbMtimeMs = safeLastModifiedMillis(this.activeDbPath);
        this.libraryPath = libraryPath;

        this.connectionLimiter = new Semaphore(config.maxConnections(), true);
        this.sessionExecutor = Executors.newVirtualThreadPerTaskExecutor();
        try {
            InetAddress bindAddr = InetAddress.getByName(config.host());
            this.serverSocket = new ServerSocket(config.port(), BACKLOG, bindAddr);
        } catch (IOException | RuntimeException e) {
            this.sessionExecutor.close();
            this.engine.close();
            throw e;
        }
    }

    public static TinyDBServer open(Path dbPath, ServerConfig config) throws IOException {
        Objects.requireNonNull(dbPath, "dbPath must not be null");
        TinyDBEngine engine = TinyDBEngine.open(dbPath);
        return new TinyDBServer(config, engine, dbPath, null);
    }

    public static TinyDBServer open(Path dbPath, Path libraryPath, ServerConfig config) throws IOException {
        Objects.requireNonNull(dbPath, "dbPath must not be null");
        Objects.requireNonNull(libraryPath, "libraryPath must not be null");
        TinyDBEngine engine = TinyDBEngine.open(dbPath, libraryPath);
        return new TinyDBServer(config, engine, dbPath, libraryPath);
    }

    public void start() {
        if (closed.get()) {
            throw new IllegalStateException("TinyDBServer is closed");
        }
        if (started.compareAndSet(false, true)) {
            this.acceptThread = Thread.ofVirtual()
                    .name("tinydb-accept-" + port())
                    .start(this::acceptLoop);
        }
    }

    public String host() {
        return config.host();
    }

    public int port() {
        return serverSocket.getLocalPort();
    }

    public boolean isRunning() {
        return started.get() && !closed.get();
    }

    public int activeConnections() {
        return activeSockets.size();
    }

    private void acceptLoop() {
        while (!closed.get()) {
            Socket socket;
            try {
                socket = serverSocket.accept();
            } catch (SocketException e) {
                if (closed.get()) {
                    return;
                }
                continue;
            } catch (IOException e) {
                if (closed.get()) {
                    return;
                }
                continue;
            }

            if (!connectionLimiter.tryAcquire()) {
                Socket rejected = socket;
                Thread.ofVirtual().name("tinydb-reject").start(() -> rejectOverloadedClient(rejected));
                continue;
            }

            if (closed.get()) {
                connectionLimiter.release();
                closeQuietly(socket);
                return;
            }

            activeSockets.add(socket);
            try {
                sessionExecutor.execute(() -> handleClient(socket));
            } catch (RuntimeException e) {
                activeSockets.remove(socket);
                connectionLimiter.release();
                closeQuietly(socket);
            }
        }
    }

    private static final class ClientSessionHolder implements AutoCloseable {
        TinyDBEngine boundEngine;
        TinyDBSession session;
        boolean authenticated;
        String parentUsername;
        String parentRole;
        boolean downgradedToDbUser;

        boolean isPrivilegedParent() {
            return authenticated && ("parent_superuser".equals(parentRole) || "admin".equals(parentRole));
        }

        @Override
        public void close() {
            if (session != null) {
                try {
                    session.close();
                } catch (RuntimeException ignored) {
                    // Best-effort close.
                }
                session = null;
                boundEngine = null;
            }
        }
    }

    private static boolean isAuthRequiredForSocket(Socket socket) {
        String env = System.getenv("TINYDB_REQUIRE_AUTH");
        if ("true".equalsIgnoreCase(env) || "1".equals(env)) {
            return true;
        }
        InetAddress remote = socket.getInetAddress();
        return remote == null || !remote.isLoopbackAddress();
    }

    private void handleClient(Socket socket) {
        try (ClientSessionHolder holder = new ClientSessionHolder()) {
            try {
                socket.setTcpNoDelay(true);
                if (config.socketTimeoutMillis() > 0) {
                    socket.setSoTimeout(config.socketTimeoutMillis());
                }

                InputStream in = new BufferedInputStream(socket.getInputStream(), 8192);
                OutputStream out = new BufferedOutputStream(socket.getOutputStream(), 8192);

                while (!closed.get()) {
                    Frame frame;
                    try {
                        frame = FrameCodec.readFrameOrEof(in);
                    } catch (ProtocolException e) {
                        sendBestEffortError(out, ErrorCodes.INVALID_ARGUMENT, e.getMessage());
                        break;
                    }
                    if (frame == null) {
                        break;
                    }

                    ProtocolMessage.Request request;
                    try {
                        request = ProtocolCodec.decodeRequest(frame);
                    } catch (ProtocolException e) {
                        sendBestEffortError(out, ErrorCodes.INVALID_ARGUMENT, e.getMessage());
                        break;
                    }

                    if (request instanceof ProtocolMessage.CloseRequest) {
                        sendResponse(out, new ProtocolMessage.UpdateOkResponse(0L, "Session closed", 0.0));
                        break;
                    }

                    boolean requireAuth = isAuthRequiredForSocket(socket);
                    boolean isPublicOp = (request instanceof ProtocolMessage.PingRequest)
                            || (request instanceof ProtocolMessage.AuthRequest);
                    ProtocolMessage.Response response;
                    if (requireAuth && !isPublicOp && !holder.authenticated) {
                        response = new ProtocolMessage.ErrorResponse(
                                ErrorCodes.PERMISSION_DENIED, "Authentication required");
                    } else {
                        response = switch (request) {
                            case ProtocolMessage.PingRequest _ -> ProtocolMessage.PongResponse.INSTANCE;
                            case ProtocolMessage.QueryRequest q -> executeOnHolder(holder, q.sql());
                            case ProtocolMessage.CheckpointRequest _ -> checkpointEngine(holder);
                            case ProtocolMessage.AuthRequest auth -> handleAuth(holder, auth);
                            case ProtocolMessage.ListFolderRequest lf -> handleListFolder(socket, lf);
                            case ProtocolMessage.OpenDbRequest openReq -> handleOpenDb(socket, holder, openReq);
                            case ProtocolMessage.SaveAsRequest saveAsReq -> handleSaveAs(socket, holder, saveAsReq);
                            case ProtocolMessage.SchemaInfoRequest _ -> handleSchemaInfo();
                            case ProtocolMessage.DbUserUpsertRequest u -> handleDbUserUpsert(holder, u);
                            case ProtocolMessage.DbUserSwitchRequest s -> handleDbUserSwitch(socket, holder, s);
                            case ProtocolMessage.DbUserListRequest _ -> handleDbUserList(holder);
                            case ProtocolMessage.ParentUserCreateRequest p -> handleParentUserCreate(socket, holder, p);
                            case ProtocolMessage.CloseRequest _ ->
                                    new ProtocolMessage.UpdateOkResponse(0L, "Session closed", 0.0);
                        };
                    }

                    try {
                        sendResponse(out, response);
                    } catch (ProtocolException e) {
                        sendBestEffortError(out, ErrorCodes.OUT_OF_MEMORY,
                                "Response exceeds maximum protocol payload size: " + e.getMessage());
                    }
                }
            } finally {
                if (holder.session != null) {
                    activeSessions.remove(holder.session);
                }
            }
        } catch (IOException | RuntimeException ignored) {
            // Normal disconnect, socket timeout, or abrupt client close.
        } finally {
            activeSockets.remove(socket);
            closeQuietly(socket);
            connectionLimiter.release();
        }
    }

    private ProtocolMessage.Response executeOnHolder(ClientSessionHolder holder, String sql) {
        engineLock.readLock().lock();
        try {
            TinyDBEngine currentEngine = this.engine;
            if (currentEngine == null || currentEngine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
            }
            if (holder.session == null || holder.boundEngine != currentEngine || holder.session.isClosed()) {
                if (holder.session != null) {
                    activeSessions.remove(holder.session);
                    holder.close();
                }
                TinyDBSession fresh = currentEngine.openSession();
                holder.boundEngine = currentEngine;
                holder.session = fresh;
                activeSessions.add(fresh);
            }
            return toWireResponse(holder.session.execute(sql));
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            engineLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response checkpointEngine(ClientSessionHolder holder) {
        if (holder.authenticated && !holder.isPrivilegedParent()) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.PERMISSION_DENIED, "CHECKPOINT requires admin privileges");
        }
        engineLock.readLock().lock();
        try {
            TinyDBEngine currentEngine = this.engine;
            if (currentEngine == null || currentEngine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
            }
            currentEngine.checkpoint();
            return new ProtocolMessage.UpdateOkResponse(0L, "Checkpoint completed", 0.0);
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            engineLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleAuth(ClientSessionHolder holder, ProtocolMessage.AuthRequest auth) {
        MasterAuthStore.AuthResult res = MasterAuthStore.authenticateOrInitialize(auth.username(), auth.password());
        if (!res.ok()) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.PERMISSION_DENIED, res.errorMessage());
        }
        holder.authenticated = true;
        holder.parentUsername = auth.username().trim();
        holder.parentRole = res.role();
        holder.downgradedToDbUser = false;
        if (holder.session != null && !holder.session.isClosed()) {
            try {
                holder.session.setParentPrincipal(holder.parentUsername, holder.parentRole);
            } catch (RuntimeException ignored) {
                // Best-effort sync with existing native session.
            }
        }
        return new ProtocolMessage.AuthOkResponse(res.role());
    }

    private ProtocolMessage.Response handleParentUserCreate(
            Socket socket, ClientSessionHolder holder, ProtocolMessage.ParentUserCreateRequest req) {
        if (holder.authenticated) {
            if (!holder.isPrivilegedParent()) {
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.PERMISSION_DENIED, "Creating parent users requires admin privileges");
            }
        } else if (isAuthRequiredForSocket(socket)) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.PERMISSION_DENIED, "Authentication required to create parent users");
        }
        MasterAuthStore.AuthResult res = MasterAuthStore.upsertParentUser(
                req.username(), req.password(), req.role());
        if (!res.ok()) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.INVALID_ARGUMENT, res.errorMessage());
        }
        return new ProtocolMessage.UpdateOkResponse(
                1L, "Created/updated user '" + req.username().trim() + "' (" + res.role() + ")", 0.0);
    }

    private TinyDBSession ensureHolderSessionLocked(ClientSessionHolder holder, TinyDBEngine currentEngine) {
        if (holder.session == null || holder.boundEngine != currentEngine || holder.session.isClosed()) {
            if (holder.session != null) {
                activeSessions.remove(holder.session);
                holder.close();
            }
            TinyDBSession fresh = currentEngine.openSession();
            if (holder.authenticated && holder.parentUsername != null && holder.parentRole != null) {
                fresh.setParentPrincipal(holder.parentUsername, holder.parentRole);
            }
            holder.boundEngine = currentEngine;
            holder.session = fresh;
            activeSessions.add(fresh);
        }
        return holder.session;
    }

    private ProtocolMessage.Response handleDbUserUpsert(
            ClientSessionHolder holder, ProtocolMessage.DbUserUpsertRequest req) {
        engineLock.readLock().lock();
        try {
            TinyDBEngine currentEngine = this.engine;
            if (currentEngine == null || currentEngine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
            }
            TinyDBSession session = ensureHolderSessionLocked(holder, currentEngine);
            session.upsertUser(req.username(), req.password(), req.role(), req.allowedTablesCsv());
            return new ProtocolMessage.UpdateOkResponse(
                    1L,
                    "Saved database user '" + req.username() + "' (" + req.role() + ")",
                    0.0);
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            engineLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleDbUserSwitch(
            Socket socket, ClientSessionHolder holder, ProtocolMessage.DbUserSwitchRequest req) {
        engineLock.readLock().lock();
        try {
            TinyDBEngine currentEngine = this.engine;
            if (currentEngine == null || currentEngine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
            }
            TinyDBSession session = ensureHolderSessionLocked(holder, currentEngine);
            if (req.resetToParent()) {
                if (holder.authenticated && holder.parentUsername != null && holder.parentRole != null) {
                    // Always restore server-verified parent identity, never client-supplied role.
                    session.setParentPrincipal(holder.parentUsername, holder.parentRole);
                    holder.downgradedToDbUser = false;
                    return new ProtocolMessage.AuthOkResponse(holder.parentRole);
                }
                if (isAuthRequiredForSocket(socket)) {
                    return new ProtocolMessage.ErrorResponse(
                            ErrorCodes.PERMISSION_DENIED,
                            "Parent authentication required before resetting session principal");
                }
                // Trusted loopback backend (e.g. hosted tdb-net) where Google auth was verified.
                String role = req.parentRole().isBlank() ? "parent_superuser" : req.parentRole();
                session.setParentPrincipal(req.username(), role);
                holder.downgradedToDbUser = false;
                return new ProtocolMessage.AuthOkResponse(role);
            }
            String role = session.authenticate(req.username(), req.password());
            holder.downgradedToDbUser = true;
            return new ProtocolMessage.AuthOkResponse(role);
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.PERMISSION_DENIED, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            engineLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleDbUserList(ClientSessionHolder holder) {
        engineLock.readLock().lock();
        try {
            TinyDBEngine currentEngine = this.engine;
            if (currentEngine == null || currentEngine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
            }
            TinyDBSession session = ensureHolderSessionLocked(holder, currentEngine);
            return new ProtocolMessage.DbUsersResponse(session.listUsersJson());
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            engineLock.readLock().unlock();
        }
    }

    private static boolean isPathAllowedForSocket(Socket socket, Path target) {
        Path normalized = target.toAbsolutePath().normalize();
        String explicitRoot = System.getenv("TINYDB_ALLOWED_ROOT");
        if (explicitRoot != null && !explicitRoot.isBlank()) {
            Path root = Path.of(explicitRoot).toAbsolutePath().normalize();
            return normalized.startsWith(root);
        }
        InetAddress remote = socket.getInetAddress();
        boolean isLoopback = remote != null && remote.isLoopbackAddress();
        if (!isLoopback) {
            Path authDir = MasterAuthStore.resolveAuthDir().toAbsolutePath().normalize();
            return normalized.startsWith(authDir);
        }
        return true;
    }

    private ProtocolMessage.Response handleListFolder(Socket socket, ProtocolMessage.ListFolderRequest req) {
        try {
            Path folder;
            if (req.folderPath().isBlank()) {
                folder = MasterAuthStore.resolveAuthDir();
                Files.createDirectories(folder);
            } else {
                folder = expandHomePath(req.folderPath());
            }
            if (!isPathAllowedForSocket(socket, folder)) {
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.PERMISSION_DENIED, "Access to folder outside allowed root is denied");
            }
            if (!Files.exists(folder)) {
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.KEY_NOT_FOUND, "Folder does not exist: " + folder);
            }
            if (!Files.isDirectory(folder)) {
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.INVALID_ARGUMENT, "Path is not a directory: " + folder);
            }
            List<ProtocolMessage.DbFileEntry> entries = new ArrayList<>();
            try (Stream<Path> stream = Files.list(folder)) {
                stream.filter(Files::isRegularFile)
                        .filter(p -> p.getFileName().toString().toLowerCase(Locale.ROOT).endsWith(".db"))
                        .sorted(Comparator.comparing(p -> p.getFileName().toString().toLowerCase(Locale.ROOT)))
                        .forEach(p -> {
                            try {
                                long size = Files.size(p);
                                long mtime = Files.getLastModifiedTime(p).toMillis();
                                entries.add(new ProtocolMessage.DbFileEntry(
                                        p.getFileName().toString(),
                                        p.toAbsolutePath().normalize().toString(),
                                        size,
                                        mtime
                                ));
                            } catch (IOException ignored) {
                                // Skip unreadable entry.
                            }
                        });
            }
            return new ProtocolMessage.FolderListResponse(
                    folder.toAbsolutePath().normalize().toString(), entries);
        } catch (IOException | RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.IO_ERROR, "Failed to list folder: " + e.getMessage());
        }
    }

    private ProtocolMessage.Response handleOpenDb(
            Socket socket, ClientSessionHolder callerHolder, ProtocolMessage.OpenDbRequest req) {
        engineLock.writeLock().lock();
        Path previousPath = this.activeDbPath;
        boolean previousTemp = this.activeDbTemporary;
        try {
            Path targetPath;
            boolean isTemp;
            if (req.dbPath().isBlank()) {
                if (!req.createIfMissing()) {
                    return new ProtocolMessage.ErrorResponse(
                            ErrorCodes.INVALID_ARGUMENT, "Database path cannot be empty when createIfMissing is false");
                }
                Path tmpDir = MasterAuthStore.resolveAuthDir().resolve("tmp");
                Files.createDirectories(tmpDir);
                targetPath = tmpDir.resolve("untitled_" + System.currentTimeMillis() + ".db")
                        .toAbsolutePath().normalize();
                isTemp = true;
            } else {
                targetPath = expandHomePath(req.dbPath());
                if (!isPathAllowedForSocket(socket, targetPath)) {
                    return new ProtocolMessage.ErrorResponse(
                            ErrorCodes.PERMISSION_DENIED, "Access to database outside allowed root is denied");
                }
                if (!req.createIfMissing() && !Files.exists(targetPath)) {
                    return new ProtocolMessage.ErrorResponse(
                            ErrorCodes.KEY_NOT_FOUND, "Database file not found: " + targetPath);
                }
                Path parent = targetPath.getParent();
                if (parent != null) {
                    Files.createDirectories(parent);
                }
                isTemp = false;
            }

            long targetMtimeMs = safeLastModifiedMillis(targetPath);
            if (targetPath.equals(this.activeDbPath)
                    && this.engine != null
                    && !this.engine.isClosed()
                    && targetMtimeMs == this.activeDbMtimeMs) {
                return new ProtocolMessage.DbOpenedResponse(
                        this.activeDbPath.toString(), this.activeDbTemporary);
            }

            closeAllSessionsAndEngineLocked(callerHolder);

            try {
                TinyDBEngine nextEngine = openEngine(targetPath);
                this.engine = nextEngine;
                this.activeDbPath = targetPath;
                this.activeDbTemporary = isTemp;
                this.activeDbMtimeMs = safeLastModifiedMillis(targetPath);
                return new ProtocolMessage.DbOpenedResponse(targetPath.toString(), isTemp);
            } catch (RuntimeException openErr) {
                // Recover previous database so a failed OPEN_DB never leaves the server bricked.
                if (previousPath != null && Files.exists(previousPath)) {
                    try {
                        this.engine = openEngine(previousPath);
                        this.activeDbPath = previousPath;
                        this.activeDbTemporary = previousTemp;
                        this.activeDbMtimeMs = safeLastModifiedMillis(previousPath);
                    } catch (RuntimeException ignored) {
                        // Best-effort recovery.
                    }
                }
                throw openErr;
            }
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (IOException | RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.IO_ERROR, "Failed to open database: " + e.getMessage());
        } finally {
            engineLock.writeLock().unlock();
        }
    }

    private ProtocolMessage.Response handleSaveAs(
            Socket socket, ClientSessionHolder callerHolder, ProtocolMessage.SaveAsRequest req) {
        if (req.targetDbPath().isBlank()) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.INVALID_ARGUMENT, "Target database path cannot be empty");
        }
        engineLock.writeLock().lock();
        Path previousPath = this.activeDbPath;
        boolean previousTemp = this.activeDbTemporary;
        try {
            Path targetPath = expandHomePath(req.targetDbPath());
            Path fileName = targetPath.getFileName();
            if (fileName == null) {
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.INVALID_ARGUMENT, "Target database path must include a filename");
            }
            if (!fileName.toString().toLowerCase(Locale.ROOT).endsWith(".db")) {
                targetPath = targetPath.resolveSibling(fileName.toString() + ".db");
            }
            if (!isPathAllowedForSocket(socket, targetPath)) {
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.PERMISSION_DENIED, "Target path outside allowed root is denied");
            }
            Path parent = targetPath.getParent();
            if (parent != null) {
                Files.createDirectories(parent);
            }

            Path oldPath = this.activeDbPath;
            Path oldWal = Path.of(oldPath.toString() + ".wal");
            Path newWal = Path.of(targetPath.toString() + ".wal");

            closeAllSessionsAndEngineLocked(callerHolder);

            try {
                if (!oldPath.equals(targetPath)) {
                    if (Files.exists(oldPath)) {
                        Files.move(oldPath, targetPath, StandardCopyOption.REPLACE_EXISTING);
                    }
                    if (Files.exists(oldWal)) {
                        if (Files.size(oldWal) > 0) {
                            Files.move(oldWal, newWal, StandardCopyOption.REPLACE_EXISTING);
                        } else {
                            Files.deleteIfExists(oldWal);
                        }
                    }
                }

                TinyDBEngine nextEngine = openEngine(targetPath);
                this.engine = nextEngine;
                this.activeDbPath = targetPath;
                this.activeDbTemporary = false;
                this.activeDbMtimeMs = safeLastModifiedMillis(targetPath);
                return new ProtocolMessage.DbOpenedResponse(targetPath.toString(), false);
            } catch (IOException | RuntimeException saveErr) {
                Path fallback = Files.exists(targetPath) ? targetPath : previousPath;
                if (fallback != null && Files.exists(fallback)) {
                    try {
                        this.engine = openEngine(fallback);
                        this.activeDbPath = fallback;
                        this.activeDbTemporary = fallback.equals(previousPath) && previousTemp;
                        this.activeDbMtimeMs = safeLastModifiedMillis(fallback);
                    } catch (RuntimeException ignored) {
                        // Best-effort recovery.
                    }
                }
                throw saveErr;
            }
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (IOException | RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.IO_ERROR, "Failed to save database: " + e.getMessage());
        } finally {
            engineLock.writeLock().unlock();
        }
    }

    private ProtocolMessage.Response handleSchemaInfo() {
        engineLock.readLock().lock();
        try {
            TinyDBEngine currentEngine = this.engine;
            if (currentEngine == null || currentEngine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
            }
            String json = currentEngine.schemaJson();
            long sizeBytes = 0L;
            if (activeDbPath != null && Files.isRegularFile(activeDbPath)) {
                try {
                    sizeBytes = Files.size(activeDbPath);
                } catch (IOException ignored) {
                    sizeBytes = 0L;
                }
            }
            String pathStr = activeDbPath != null ? activeDbPath.toString() : "";
            return SchemaJsonParser.parse(json, pathStr, activeDbTemporary, sizeBytes);
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            engineLock.readLock().unlock();
        }
    }

    private void closeAllSessionsAndEngineLocked(ClientSessionHolder callerHolder) {
        if (callerHolder != null && callerHolder.session != null) {
            activeSessions.remove(callerHolder.session);
            callerHolder.close();
        }
        for (TinyDBSession s : activeSessions) {
            try {
                s.close();
            } catch (RuntimeException ignored) {
                // Best-effort close.
            }
        }
        activeSessions.clear();

        TinyDBEngine old = this.engine;
        if (old != null && !old.isClosed()) {
            try {
                old.checkpoint();
            } catch (RuntimeException ignored) {
                // Best-effort checkpoint before closing.
            }
            old.close();
        }
    }

    private TinyDBEngine openEngine(Path dbPath) {
        return (libraryPath != null)
                ? TinyDBEngine.open(dbPath, libraryPath)
                : TinyDBEngine.open(dbPath);
    }

    private static long safeLastModifiedMillis(Path path) {
        try {
            return Files.isRegularFile(path) ? Files.getLastModifiedTime(path).toMillis() : -1L;
        } catch (IOException ignored) {
            return -1L;
        }
    }

    private static Path expandHomePath(String rawPath) {
        String trimmed = rawPath.trim();
        if (trimmed.equals("~")) {
            return Path.of(System.getProperty("user.home", ".")).toAbsolutePath().normalize();
        }
        if (trimmed.startsWith("~/") || trimmed.startsWith("~\\")) {
            return Path.of(System.getProperty("user.home", "."), trimmed.substring(2))
                    .toAbsolutePath().normalize();
        }
        return Path.of(trimmed).toAbsolutePath().normalize();
    }

    private static ProtocolMessage.Response toWireResponse(QueryResponse qr) {
        if (!qr.ok()) {
            return new ProtocolMessage.ErrorResponse(qr.errorCode(), qr.message());
        }
        if (qr.hasResultSet()) {
            List<List<WireValue>> wireRows = new ArrayList<>(qr.rows().size());
            for (List<CellValue> row : qr.rows()) {
                List<WireValue> wireRow = new ArrayList<>(row.size());
                for (CellValue cell : row) {
                    wireRow.add(toWireValue(cell));
                }
                wireRows.add(wireRow);
            }
            return new ProtocolMessage.ResultSetResponse(
                    qr.columns(), wireRows, qr.usedIndex(), qr.elapsedMs());
        }
        return new ProtocolMessage.UpdateOkResponse(
                qr.affectedRows(), qr.message(), qr.elapsedMs());
    }

    private static WireValue toWireValue(CellValue cell) {
        return switch (cell) {
            case CellValue.NullVal _ -> WireValue.NullValue.INSTANCE;
            case CellValue.IntVal iv -> new WireValue.IntValue(iv.value());
            case CellValue.DoubleVal dv -> new WireValue.DoubleValue(dv.value());
            case CellValue.StringVal sv -> new WireValue.StringValue(sv.value());
            case CellValue.BoolVal bv -> new WireValue.BoolValue(bv.value());
        };
    }

    private static void sendResponse(OutputStream out, ProtocolMessage.Response response) throws IOException {
        Frame responseFrame = ProtocolCodec.encode(response);
        FrameCodec.writeFrame(out, responseFrame);
    }

    private static void sendBestEffortError(OutputStream out, int code, String message) {
        try {
            Frame errFrame = ProtocolCodec.encode(new ProtocolMessage.ErrorResponse(code, message));
            FrameCodec.writeFrame(out, errFrame);
        } catch (IOException ignored) {
            // Connection may already be broken.
        }
    }

    private static void rejectOverloadedClient(Socket socket) {
        try (socket) {
            socket.setSoTimeout(1_000);
            sendBestEffortError(
                    socket.getOutputStream(),
                    ErrorCodes.IO_ERROR,
                    "Maximum concurrent connections exceeded");
        } catch (IOException ignored) {
            // Best-effort rejection.
        }
    }

    private static void closeQuietly(Socket socket) {
        try {
            socket.close();
        } catch (IOException ignored) {
            // Ignore close errors.
        }
    }

    @Override
    public void close() {
        if (!closed.compareAndSet(false, true)) {
            return;
        }

        try {
            serverSocket.close();
        } catch (IOException ignored) {
            // Stop accepting new sockets.
        }

        for (Socket socket : activeSockets) {
            closeQuietly(socket);
        }
        for (TinyDBSession session : activeSessions) {
            try {
                session.close();
            } catch (RuntimeException ignored) {
                // Best-effort session close on shutdown.
            }
        }

        Thread acceptor = this.acceptThread;
        if (acceptor != null) {
            try {
                acceptor.join(2_000L);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }

        sessionExecutor.shutdownNow();
        try {
            sessionExecutor.awaitTermination(5, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }

        engineLock.writeLock().lock();
        try {
            for (TinyDBSession session : activeSessions) {
                try {
                    session.close();
                } catch (RuntimeException ignored) {
                    // Best-effort session close on shutdown.
                }
            }
            activeSessions.clear();

            TinyDBEngine currentEngine = this.engine;
            if (currentEngine != null && !currentEngine.isClosed()) {
                try {
                    currentEngine.checkpoint();
                } catch (RuntimeException ignored) {
                    // Best-effort checkpoint on shutdown.
                }
                currentEngine.close();
            }
        } finally {
            engineLock.writeLock().unlock();
        }
    }
}

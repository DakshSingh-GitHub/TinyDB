package io.tdb.server;

import io.tdb.nativebridge.CellValue;
import io.tdb.nativebridge.QueryResponse;
import io.tdb.nativebridge.TdbCursor;
import io.tdb.nativebridge.TdbEngine;
import io.tdb.nativebridge.TdbNativeException;
import io.tdb.nativebridge.TdbSession;
import io.tdb.protocol.ErrorCodes;
import io.tdb.protocol.Frame;
import io.tdb.protocol.FrameCodec;
import io.tdb.protocol.ProtocolCodec;
import io.tdb.protocol.ProtocolException;
import io.tdb.protocol.ProtocolMessage;
import io.tdb.protocol.WireValue;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketException;
import java.security.GeneralSecurityException;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLServerSocket;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;
import java.util.Map;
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
 * Virtual-thread TCP server exposing a {@link TdbEngine} over the TDB binary wire protocol.
 */
public final class TdbServer implements AutoCloseable {

    private static final int BACKLOG = 128;

    /**
     * Per-database engine holder enabling concurrent multi-database multiplexing
     * without one client's OPEN_DB kicking other clients off their databases.
     */
    private static final class ManagedEngine {
        final Path dbPath;
        final boolean temporary;
        final TdbEngine engine;
        final long openedMtimeMs;
        final ReentrantReadWriteLock rwLock = new ReentrantReadWriteLock(true);
        final Set<TdbSession> sessions = ConcurrentHashMap.newKeySet();
        volatile long lastUsedMs = System.currentTimeMillis();

        ManagedEngine(Path dbPath, boolean temporary, TdbEngine engine, long openedMtimeMs) {
            this.dbPath = dbPath;
            this.temporary = temporary;
            this.engine = engine;
            this.openedMtimeMs = openedMtimeMs;
        }

        void closeAllSessionsAndEngine() {
            for (TdbSession s : sessions) {
                try {
                    s.close();
                } catch (RuntimeException ignored) {
                    // Best-effort close.
                }
            }
            sessions.clear();
            if (!engine.isClosed()) {
                try {
                    engine.checkpoint();
                } catch (RuntimeException ignored) {
                    // Best-effort checkpoint before close.
                }
                engine.close();
            }
        }
    }

    private final ServerConfig config;
    private final Path libraryPath;
    private final Object registryLock = new Object();
    private final ConcurrentHashMap<Path, ManagedEngine> engines = new ConcurrentHashMap<>();
    private volatile Path defaultDbPath;
    private final ServerSocket serverSocket;
    private final ExecutorService sessionExecutor;
    private final Semaphore connectionLimiter;
    private final Set<Socket> activeSockets = ConcurrentHashMap.newKeySet();
    private final AtomicBoolean started = new AtomicBoolean(false);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private volatile Thread acceptThread;

    private TdbServer(ServerConfig config, TdbEngine engine, Path dbPath, Path libraryPath) throws IOException {
        this.config = Objects.requireNonNull(config, "config must not be null");
        Objects.requireNonNull(engine, "engine must not be null");
        Path normalized = dbPath.toAbsolutePath().normalize();
        this.defaultDbPath = normalized;
        this.libraryPath = libraryPath;
        this.engines.put(normalized, new ManagedEngine(
                normalized, false, engine, safeLastModifiedMillis(normalized)));

        this.connectionLimiter = new Semaphore(config.maxConnections(), true);
        this.sessionExecutor = Executors.newVirtualThreadPerTaskExecutor();
        try {
            InetAddress bindAddr = InetAddress.getByName(config.host());
            if (config.tlsEnabled()) {
                SSLContext sslContext = TlsContextFactory.createServerContext(
                        config.tlsCertPath(), config.tlsKeyPath());
                SSLServerSocket sslServerSocket = (SSLServerSocket) sslContext
                        .getServerSocketFactory()
                        .createServerSocket(config.port(), BACKLOG, bindAddr);
                sslServerSocket.setEnabledProtocols(new String[]{"TLSv1.3"});
                this.serverSocket = sslServerSocket;
            } else {
                this.serverSocket = new ServerSocket(config.port(), BACKLOG, bindAddr);
            }
        } catch (GeneralSecurityException e) {
            this.sessionExecutor.close();
            engine.close();
            this.engines.clear();
            throw new IOException("Failed to initialize TLS 1.3 server context: " + e.getMessage(), e);
        } catch (IOException | RuntimeException e) {
            this.sessionExecutor.close();
            engine.close();
            this.engines.clear();
            throw e;
        }
    }

    public static TdbServer open(Path dbPath, ServerConfig config) throws IOException {
        Objects.requireNonNull(dbPath, "dbPath must not be null");
        TdbEngine engine = TdbEngine.open(dbPath, config.encryptionKey());
        return new TdbServer(config, engine, dbPath, null);
    }

    public static TdbServer open(Path dbPath, Path libraryPath, ServerConfig config) throws IOException {
        Objects.requireNonNull(dbPath, "dbPath must not be null");
        Objects.requireNonNull(libraryPath, "libraryPath must not be null");
        TdbEngine engine = TdbEngine.open(dbPath, libraryPath, config.encryptionKey());
        return new TdbServer(config, engine, dbPath, libraryPath);
    }

    public void start() {
        if (closed.get()) {
            throw new IllegalStateException("TdbServer is closed");
        }
        if (started.compareAndSet(false, true)) {
            this.acceptThread = Thread.ofVirtual()
                    .name("tdb-accept-" + port())
                    .start(this::acceptLoop);
        }
    }

    private final ConcurrentHashMap<TdbSession, Path> pgSessionPaths = new ConcurrentHashMap<>();

    public record PgSessionHandle(TdbSession session, String databaseName, Path dbPath) {
    }

    public PgSessionHandle openPgSession(String requestedDatabase) {
        Path targetPath = this.defaultDbPath;
        if (requestedDatabase != null && !requestedDatabase.isBlank()) {
            String trimmed = requestedDatabase.trim();
            Path baseDir = (this.defaultDbPath != null) ? this.defaultDbPath.getParent() : null;
            if (baseDir != null) {
                Path candidate = baseDir.resolve(trimmed).toAbsolutePath().normalize();
                if (!candidate.toString().toLowerCase(java.util.Locale.ROOT).endsWith(".db")) {
                    Path withExt = baseDir.resolve(trimmed + ".db").toAbsolutePath().normalize();
                    if (Files.isRegularFile(withExt) || engines.containsKey(withExt)) {
                        candidate = withExt;
                    }
                }
                if (candidate.startsWith(baseDir)
                        && (engines.containsKey(candidate) || Files.isRegularFile(candidate))) {
                    targetPath = candidate;
                }
            }
        }
        if (targetPath == null) {
            return null;
        }
        final Path finalTarget = targetPath;
        ManagedEngine managed = engines.compute(finalTarget, (k, existing) -> {
            if (existing != null && !existing.engine.isClosed()) {
                return existing;
            }
            if (!Files.isRegularFile(k)) {
                return existing;
            }
            try {
                TdbEngine opened = openEngine(k);
                return new ManagedEngine(k, false, opened, safeLastModifiedMillis(k));
            } catch (RuntimeException ignored) {
                return existing;
            }
        });
        if (managed == null || managed.engine.isClosed()) {
            targetPath = this.defaultDbPath;
            managed = (targetPath != null) ? engines.get(targetPath) : null;
        }
        if (managed == null || managed.engine.isClosed()) {
            return null;
        }
        TdbSession session = managed.engine.openSession();
        managed.sessions.add(session);
        managed.lastUsedMs = System.currentTimeMillis();
        pgSessionPaths.put(session, targetPath);
        String dbName = targetPath.getFileName() != null ? targetPath.getFileName().toString() : "default";
        return new PgSessionHandle(session, dbName, targetPath);
    }

    public TdbSession openDefaultSession() {
        Path path = this.defaultDbPath;
        ManagedEngine managed = (path != null) ? engines.get(path) : null;
        if (managed == null || managed.engine.isClosed()) {
            return null;
        }
        TdbSession session = managed.engine.openSession();
        managed.sessions.add(session);
        managed.lastUsedMs = System.currentTimeMillis();
        return session;
    }

    public void closeDefaultSession(TdbSession session) {
        if (session == null) {
            return;
        }
        Path path = pgSessionPaths.remove(session);
        if (path == null) {
            path = this.defaultDbPath;
        }
        ManagedEngine managed = (path != null) ? engines.get(path) : null;
        if (managed != null) {
            managed.sessions.remove(session);
        }
        try {
            session.close();
        } catch (RuntimeException ignored) {
            // Best-effort close.
        }
    }

    public String schemaJsonForPgSession(TdbSession session) {
        Path path = pgSessionPaths.getOrDefault(session, this.defaultDbPath);
        ManagedEngine managed = (path != null) ? engines.get(path) : null;
        if (managed == null || managed.engine.isClosed()) {
            return "{}";
        }
        try {
            return managed.engine.schemaJson();
        } catch (RuntimeException e) {
            return "{}";
        }
    }

    public boolean isAuthRequired(Socket socket) {
        return isAuthRequiredForSocket(socket);
    }

    public boolean authenticatePgSession(TdbSession session, String username, String password) {
        MasterAuthStore.AuthResult parentRes = MasterAuthStore.authenticateOrInitialize(username, password);
        if (parentRes.ok()) {
            try {
                session.setParentPrincipal(username, parentRes.role());
                return true;
            } catch (RuntimeException e) {
                return false;
            }
        }
        try {
            session.authenticate(username, password);
            return true;
        } catch (RuntimeException e) {
            return false;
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

    public int openDatabaseCount() {
        return engines.size();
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
                Thread.ofVirtual().name("tdb-reject").start(() -> rejectOverloadedClient(rejected));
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
        ManagedEngine boundManaged;
        TdbSession session;
        final Map<Long, OpenCursorState> openCursors = new ConcurrentHashMap<>();
        long nextCursorId = 1L;
        boolean authenticated;
        String parentUsername;
        String parentRole;
        boolean downgradedToDbUser;

        static final class OpenCursorState {
            final TdbCursor cursor;
            final List<List<WireValue>> pendingRows = new ArrayList<>();
            int pendingPos = 0;
            boolean backendHasMore = true;
            final List<String> columns;
            final boolean usedIndex;

            OpenCursorState(TdbCursor cursor, List<String> columns, boolean usedIndex) {
                this.cursor = cursor;
                this.columns = columns;
                this.usedIndex = usedIndex;
            }
        }

        boolean isPrivilegedParent() {
            return authenticated && ("parent_superuser".equals(parentRole) || "admin".equals(parentRole));
        }

        void closeAllCursors() {
            for (OpenCursorState st : openCursors.values()) {
                try {
                    st.cursor.close();
                } catch (RuntimeException ignored) {
                    // Best-effort close.
                }
            }
            openCursors.clear();
        }

        void detachSession() {
            closeAllCursors();
            if (session != null) {
                if (boundManaged != null) {
                    boundManaged.sessions.remove(session);
                    boundManaged.lastUsedMs = System.currentTimeMillis();
                }
                try {
                    session.close();
                } catch (RuntimeException ignored) {
                    // Best-effort close.
                }
                session = null;
            }
        }

        @Override
        public void close() {
            detachSession();
            boundManaged = null;
        }
    }

    private static boolean isAuthRequiredForSocket(Socket socket) {
        String env = System.getenv("TDB_REQUIRE_AUTH");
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
                            case ProtocolMessage.SchemaInfoRequest _ -> handleSchemaInfo(holder);
                            case ProtocolMessage.DbUserUpsertRequest u -> handleDbUserUpsert(holder, u);
                            case ProtocolMessage.DbUserSwitchRequest s -> handleDbUserSwitch(socket, holder, s);
                            case ProtocolMessage.DbUserListRequest _ -> handleDbUserList(holder);
                            case ProtocolMessage.ParentUserCreateRequest p -> handleParentUserCreate(socket, holder, p);
                            case ProtocolMessage.PrepareStmtRequest prep -> handlePrepareStmt(holder, prep.sql());
                            case ProtocolMessage.ExecPreparedRequest execP -> handleExecPrepared(holder, execP);
                            case ProtocolMessage.CloseStmtRequest closeP -> handleCloseStmt(holder, closeP.stmtId());
                            case ProtocolMessage.QueryStreamRequest qs -> handleQueryStream(holder, qs);
                            case ProtocolMessage.FetchBatchRequest fb -> handleFetchBatch(holder, fb);
                            case ProtocolMessage.CloseCursorRequest cc -> handleCloseCursor(holder, cc.cursorId());
                            case ProtocolMessage.SessionSetScopeRequest ss ->
                                    handleSessionSetScope(socket, holder, ss);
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
                holder.detachSession();
            }
        } catch (IOException | RuntimeException ignored) {
            // Normal disconnect, socket timeout, or abrupt client close.
        } finally {
            activeSockets.remove(socket);
            closeQuietly(socket);
            connectionLimiter.release();
        }
    }

    private ManagedEngine resolveBoundEngine(ClientSessionHolder holder) {
        ManagedEngine bound = holder.boundManaged;
        if (bound != null && !bound.engine.isClosed()) {
            return bound;
        }
        Path fallbackPath = this.defaultDbPath;
        ManagedEngine def = (fallbackPath != null) ? engines.get(fallbackPath) : null;
        if (def != null && !def.engine.isClosed()) {
            holder.detachSession();
            holder.boundManaged = def;
            return def;
        }
        return null;
    }

    private ProtocolMessage.Response executeOnHolder(ClientSessionHolder holder, String sql) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            managed.lastUsedMs = System.currentTimeMillis();
            TdbSession session = ensureHolderSessionLocked(holder, managed);
            return toWireResponse(session.execute(sql));
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handlePrepareStmt(ClientSessionHolder holder, String sql) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            managed.lastUsedMs = System.currentTimeMillis();
            TdbSession session = ensureHolderSessionLocked(holder, managed);
            TdbSession.PreparedStatementInfo info = session.prepare(sql);
            return new ProtocolMessage.StmtPreparedResponse(info.stmtId(), info.paramCount());
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException | IllegalArgumentException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.INVALID_ARGUMENT, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleExecPrepared(
            ClientSessionHolder holder, ProtocolMessage.ExecPreparedRequest req) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            managed.lastUsedMs = System.currentTimeMillis();
            TdbSession session = ensureHolderSessionLocked(holder, managed);
            List<CellValue> params = new ArrayList<>(req.params().size());
            for (WireValue wv : req.params()) {
                params.add(toCellValue(wv));
            }
            return toWireResponse(session.executePrepared(req.stmtId(), params));
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException | IllegalArgumentException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.INVALID_ARGUMENT, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleCloseStmt(ClientSessionHolder holder, long stmtId) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            TdbSession session = ensureHolderSessionLocked(holder, managed);
            session.closePrepared(stmtId);
            return ProtocolMessage.StmtClosedResponse.INSTANCE;
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private static final int STREAM_BATCH_BYTE_LIMIT = 4 * 1024 * 1024; // 4 MiB (< 16 MiB frame max)

    private static int estimateRowBytes(List<WireValue> row) {
        int bytes = 8;
        for (WireValue v : row) {
            if (v instanceof WireValue.NullValue) {
                bytes += 1;
            } else if (v instanceof WireValue.BoolValue) {
                bytes += 2;
            } else if (v instanceof WireValue.DateValue) {
                bytes += 5;
            } else if (v instanceof WireValue.IntValue
                    || v instanceof WireValue.DoubleValue
                    || v instanceof WireValue.TimestampValue) {
                bytes += 9;
            } else if (v instanceof WireValue.StringValue sv) {
                bytes += 5 + sv.value().length() * 3;
            } else if (v instanceof WireValue.JsonValue jv) {
                bytes += 5 + jv.value().length() * 3;
            } else if (v instanceof WireValue.NumericValue nv) {
                bytes += 5 + nv.value().length() * 3;
            } else if (v instanceof WireValue.UuidValue) {
                bytes += 21;
            } else if (v instanceof WireValue.BlobValue bl) {
                bytes += 5 + bl.value().length;
            }
        }
        return bytes;
    }

    private static List<WireValue> toWireRow(List<CellValue> cellRow) {
        List<WireValue> wireRow = new ArrayList<>(cellRow.size());
        for (CellValue cell : cellRow) {
            wireRow.add(toWireValue(cell));
        }
        return wireRow;
    }

    private ProtocolMessage.Response handleQueryStream(
            ClientSessionHolder holder, ProtocolMessage.QueryStreamRequest req) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        int effBatch = req.batchSize() <= 0 ? 1000 : req.batchSize();
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            managed.lastUsedMs = System.currentTimeMillis();
            TdbSession session = ensureHolderSessionLocked(holder, managed);
            TdbCursor cursor = session.openCursor(req.sql());
            try {
                TdbCursor.CursorBatch first = cursor.fetch(effBatch);
                QueryResponse qr = first.response();
                if (!qr.ok()) {
                    cursor.close();
                    return new ProtocolMessage.ErrorResponse(
                            qr.errorCode() >= 0 ? qr.errorCode() : ErrorCodes.IO_ERROR,
                            qr.message());
                }

                List<List<WireValue>> emitRows = new ArrayList<>();
                int accBytes = 0;
                List<List<WireValue>> overflow = new ArrayList<>();
                for (List<CellValue> cr : qr.rows()) {
                    List<WireValue> wr = toWireRow(cr);
                    int rBytes = estimateRowBytes(wr);
                    if (!emitRows.isEmpty() && accBytes + rBytes > STREAM_BATCH_BYTE_LIMIT) {
                        overflow.add(wr);
                    } else {
                        emitRows.add(wr);
                        accBytes += rBytes;
                    }
                }
                boolean hasMore = first.hasMore() || !overflow.isEmpty();
                long cursorId = 0L;
                if (hasMore) {
                    cursorId = holder.nextCursorId++;
                    ClientSessionHolder.OpenCursorState st =
                            new ClientSessionHolder.OpenCursorState(cursor, qr.columns(), qr.usedIndex());
                    st.pendingRows.addAll(overflow);
                    st.backendHasMore = first.hasMore();
                    holder.openCursors.put(cursorId, st);
                } else {
                    cursor.close();
                }
                return new ProtocolMessage.StreamOpenedResponse(
                        cursorId, qr.usedIndex(), qr.elapsedMs(), hasMore, qr.columns(), emitRows);
            } catch (RuntimeException e) {
                cursor.close();
                throw e;
            }
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException | IllegalArgumentException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.INVALID_ARGUMENT, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleFetchBatch(
            ClientSessionHolder holder, ProtocolMessage.FetchBatchRequest req) {
        ClientSessionHolder.OpenCursorState st = holder.openCursors.get(req.cursorId());
        if (st == null) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.INVALID_ARGUMENT, "Unknown or closed cursor id: " + req.cursorId());
        }
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        int effBatch = req.batchSize() <= 0 ? 1000 : req.batchSize();
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            managed.lastUsedMs = System.currentTimeMillis();

            List<List<WireValue>> emitRows = new ArrayList<>();
            int accBytes = 0;

            while (st.pendingPos < st.pendingRows.size() && emitRows.size() < effBatch) {
                List<WireValue> wr = st.pendingRows.get(st.pendingPos);
                int rBytes = estimateRowBytes(wr);
                if (!emitRows.isEmpty() && accBytes + rBytes > STREAM_BATCH_BYTE_LIMIT) {
                    break;
                }
                emitRows.add(wr);
                accBytes += rBytes;
                st.pendingPos++;
            }
            if (st.pendingPos >= st.pendingRows.size()) {
                st.pendingRows.clear();
                st.pendingPos = 0;
            }

            if (emitRows.size() < effBatch && accBytes < STREAM_BATCH_BYTE_LIMIT && st.backendHasMore) {
                int need = effBatch - emitRows.size();
                TdbCursor.CursorBatch fetched = st.cursor.fetch(need);
                QueryResponse qr = fetched.response();
                if (!qr.ok()) {
                    holder.openCursors.remove(req.cursorId());
                    st.cursor.close();
                    return new ProtocolMessage.ErrorResponse(
                            qr.errorCode() >= 0 ? qr.errorCode() : ErrorCodes.IO_ERROR,
                            qr.message());
                }
                st.backendHasMore = fetched.hasMore();
                for (List<CellValue> cr : qr.rows()) {
                    List<WireValue> wr = toWireRow(cr);
                    int rBytes = estimateRowBytes(wr);
                    if (!emitRows.isEmpty() && accBytes + rBytes > STREAM_BATCH_BYTE_LIMIT) {
                        st.pendingRows.add(wr);
                    } else {
                        emitRows.add(wr);
                        accBytes += rBytes;
                    }
                }
            }

            boolean hasMore = (st.pendingPos < st.pendingRows.size()) || st.backendHasMore;
            if (!hasMore) {
                holder.openCursors.remove(req.cursorId());
                st.cursor.close();
            }
            return new ProtocolMessage.BatchDataResponse(hasMore, emitRows);
        } catch (TdbNativeException e) {
            holder.openCursors.remove(req.cursorId());
            st.cursor.close();
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleCloseCursor(ClientSessionHolder holder, long cursorId) {
        ClientSessionHolder.OpenCursorState st = holder.openCursors.remove(cursorId);
        if (st != null) {
            try {
                st.cursor.close();
            } catch (RuntimeException ignored) {
                // Best-effort close.
            }
        }
        return ProtocolMessage.CursorClosedResponse.INSTANCE;
    }

    private static CellValue toCellValue(WireValue val) {
        return switch (val) {
            case WireValue.NullValue _ -> CellValue.NullVal.INSTANCE;
            case WireValue.IntValue iv -> new CellValue.IntVal(iv.value());
            case WireValue.DoubleValue dv -> new CellValue.DoubleVal(dv.value());
            case WireValue.StringValue sv -> new CellValue.StringVal(sv.value());
            case WireValue.BoolValue bv -> new CellValue.BoolVal(bv.value());
            case WireValue.BlobValue bl -> new CellValue.BlobVal(bl.value());
            case WireValue.TimestampValue ts -> new CellValue.TimestampVal(ts.microsSinceEpoch());
            case WireValue.DateValue dt -> new CellValue.DateVal(dt.daysSinceEpoch());
            case WireValue.JsonValue jv -> new CellValue.JsonVal(jv.value());
            case WireValue.NumericValue nv -> new CellValue.NumericVal(nv.value());
            case WireValue.UuidValue uv -> new CellValue.UuidVal(uv.value());
        };
    }

    private ProtocolMessage.Response checkpointEngine(ClientSessionHolder holder) {
        if (holder.authenticated && !holder.isPrivilegedParent()) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.PERMISSION_DENIED, "CHECKPOINT requires admin privileges");
        }
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            managed.engine.checkpoint();
            return new ProtocolMessage.UpdateOkResponse(0L, "Checkpoint completed", 0.0);
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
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

    private TdbSession ensureHolderSessionLocked(ClientSessionHolder holder, ManagedEngine managed) {
        if (holder.session == null || holder.boundManaged != managed || holder.session.isClosed()) {
            holder.detachSession();
            TdbSession fresh = managed.engine.openSession();
            if (holder.authenticated && holder.parentUsername != null && holder.parentRole != null) {
                fresh.setParentPrincipal(holder.parentUsername, holder.parentRole);
            }
            holder.boundManaged = managed;
            holder.session = fresh;
            managed.sessions.add(fresh);
        }
        return holder.session;
    }

    private ProtocolMessage.Response handleDbUserUpsert(
            ClientSessionHolder holder, ProtocolMessage.DbUserUpsertRequest req) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            TdbSession session = ensureHolderSessionLocked(holder, managed);
            session.upsertUser(req.username(), req.password(), req.role(), req.allowedTablesCsv());
            return new ProtocolMessage.UpdateOkResponse(
                    1L,
                    "Saved database user '" + req.username() + "' (" + req.role() + ")",
                    0.0);
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleDbUserSwitch(
            Socket socket, ClientSessionHolder holder, ProtocolMessage.DbUserSwitchRequest req) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            TdbSession session = ensureHolderSessionLocked(holder, managed);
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
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.PERMISSION_DENIED, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleSessionSetScope(
            Socket socket, ClientSessionHolder holder, ProtocolMessage.SessionSetScopeRequest req) {
        if (holder.authenticated) {
            if (!holder.isPrivilegedParent()) {
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.PERMISSION_DENIED,
                        "Delegating session scope requires privileged parent authentication");
            }
        } else if (isAuthRequiredForSocket(socket)) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.PERMISSION_DENIED,
                    "Authentication required before setting session scope");
        }
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            TdbSession session = ensureHolderSessionLocked(holder, managed);
            session.setScopedPrincipal(req.username(), req.role(), req.allowedTablesCsv());
            holder.downgradedToDbUser = true;
            return new ProtocolMessage.ScopeSetResponse(req.username(), req.role());
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.INVALID_ARGUMENT, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private ProtocolMessage.Response handleDbUserList(ClientSessionHolder holder) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            TdbSession session = ensureHolderSessionLocked(holder, managed);
            return new ProtocolMessage.DbUsersResponse(session.listUsersJson());
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private static boolean isPathAllowedForSocket(Socket socket, Path target) {
        Path normalized = target.toAbsolutePath().normalize();
        String explicitRoot = System.getenv("TDB_ALLOWED_ROOT");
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

            // Detach only this caller's session from its previous database.
            callerHolder.detachSession();

            ManagedEngine targetManaged;
            synchronized (registryLock) {
                long targetMtimeMs = safeLastModifiedMillis(targetPath);
                ManagedEngine existing = engines.get(targetPath);
                if (existing != null && !existing.engine.isClosed()) {
                    if (targetMtimeMs == existing.openedMtimeMs) {
                        existing.lastUsedMs = System.currentTimeMillis();
                        targetManaged = existing;
                    } else {
                        // File was modified externally (e.g., re-uploaded): reload only this DB.
                        existing.rwLock.writeLock().lock();
                        try {
                            existing.closeAllSessionsAndEngine();
                            engines.remove(targetPath);
                            TdbEngine reopened = openEngine(targetPath);
                            targetManaged = new ManagedEngine(
                                    targetPath, isTemp, reopened, safeLastModifiedMillis(targetPath));
                            engines.put(targetPath, targetManaged);
                        } finally {
                            existing.rwLock.writeLock().unlock();
                        }
                    }
                } else {
                    TdbEngine opened = openEngine(targetPath);
                    targetManaged = new ManagedEngine(
                            targetPath, isTemp, opened, safeLastModifiedMillis(targetPath));
                    engines.put(targetPath, targetManaged);
                }
            }

            callerHolder.boundManaged = targetManaged;
            return new ProtocolMessage.DbOpenedResponse(
                    targetManaged.dbPath.toString(), targetManaged.temporary);
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (IOException | RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.IO_ERROR, "Failed to open database: " + e.getMessage());
        }
    }

    private ProtocolMessage.Response handleSaveAs(
            Socket socket, ClientSessionHolder callerHolder, ProtocolMessage.SaveAsRequest req) {
        if (req.targetDbPath().isBlank()) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.INVALID_ARGUMENT, "Target database path cannot be empty");
        }
        ManagedEngine source = resolveBoundEngine(callerHolder);
        if (source == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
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

            callerHolder.detachSession();

            synchronized (registryLock) {
                Path oldPath = source.dbPath;
                Path oldWal = Path.of(oldPath.toString() + ".wal");
                Path newWal = Path.of(targetPath.toString() + ".wal");

                // Close any existing engine already open at targetPath if different from source.
                ManagedEngine existingTarget = (!oldPath.equals(targetPath)) ? engines.remove(targetPath) : null;
                if (existingTarget != null) {
                    existingTarget.rwLock.writeLock().lock();
                    try {
                        existingTarget.closeAllSessionsAndEngine();
                    } finally {
                        existingTarget.rwLock.writeLock().unlock();
                    }
                }

                source.rwLock.writeLock().lock();
                try {
                    source.closeAllSessionsAndEngine();
                    engines.remove(oldPath);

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

                    TdbEngine nextEngine = openEngine(targetPath);
                    ManagedEngine nextManaged = new ManagedEngine(
                            targetPath, false, nextEngine, safeLastModifiedMillis(targetPath));
                    engines.put(targetPath, nextManaged);
                    if (oldPath.equals(this.defaultDbPath)) {
                        this.defaultDbPath = targetPath;
                    }
                    callerHolder.boundManaged = nextManaged;
                    return new ProtocolMessage.DbOpenedResponse(targetPath.toString(), false);
                } catch (IOException | RuntimeException saveErr) {
                    Path fallback = Files.exists(targetPath) ? targetPath : oldPath;
                    if (Files.exists(fallback)) {
                        try {
                            TdbEngine recEngine = openEngine(fallback);
                            ManagedEngine recManaged = new ManagedEngine(
                                    fallback,
                                    fallback.equals(oldPath) && source.temporary,
                                    recEngine,
                                    safeLastModifiedMillis(fallback));
                            engines.put(fallback, recManaged);
                            callerHolder.boundManaged = recManaged;
                        } catch (RuntimeException ignored) {
                            // Best-effort recovery.
                        }
                    }
                    throw saveErr;
                } finally {
                    source.rwLock.writeLock().unlock();
                }
            }
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (IOException | RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(
                    ErrorCodes.IO_ERROR, "Failed to save database: " + e.getMessage());
        }
    }

    private ProtocolMessage.Response handleSchemaInfo(ClientSessionHolder holder) {
        ManagedEngine managed = resolveBoundEngine(holder);
        if (managed == null) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "No active database engine");
        }
        managed.rwLock.readLock().lock();
        try {
            if (managed.engine.isClosed()) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Database engine is closed");
            }
            String json = managed.engine.schemaJson();
            long sizeBytes = 0L;
            if (Files.isRegularFile(managed.dbPath)) {
                try {
                    sizeBytes = Files.size(managed.dbPath);
                } catch (IOException ignored) {
                    sizeBytes = 0L;
                }
            }
            return SchemaJsonParser.parse(json, managed.dbPath.toString(), managed.temporary, sizeBytes);
        } catch (TdbNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR, e.getMessage());
        } catch (RuntimeException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            managed.rwLock.readLock().unlock();
        }
    }

    private TdbEngine openEngine(Path dbPath) {
        return (libraryPath != null)
                ? TdbEngine.open(dbPath, libraryPath, config.encryptionKey())
                : TdbEngine.open(dbPath, config.encryptionKey());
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
            case CellValue.BlobVal bl -> new WireValue.BlobValue(bl.value());
            case CellValue.TimestampVal ts -> new WireValue.TimestampValue(ts.microsSinceEpoch());
            case CellValue.DateVal dt -> new WireValue.DateValue(dt.daysSinceEpoch());
            case CellValue.JsonVal jv -> new WireValue.JsonValue(jv.value());
            case CellValue.NumericVal nv -> new WireValue.NumericValue(nv.value());
            case CellValue.UuidVal uv -> new WireValue.UuidValue(uv.value());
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

        synchronized (registryLock) {
            for (ManagedEngine managed : engines.values()) {
                managed.rwLock.writeLock().lock();
                try {
                    managed.closeAllSessionsAndEngine();
                } finally {
                    managed.rwLock.writeLock().unlock();
                }
            }
            engines.clear();
        }
    }
}

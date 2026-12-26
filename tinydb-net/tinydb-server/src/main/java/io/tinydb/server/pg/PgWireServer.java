package io.tinydb.server.pg;

import io.tinydb.nativebridge.CellValue;
import io.tinydb.nativebridge.QueryResponse;
import io.tinydb.nativebridge.TinyDBNativeException;
import io.tinydb.nativebridge.TinyDBSession;
import io.tinydb.protocol.ErrorCodes;
import io.tinydb.server.TinyDBServer;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketException;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Semaphore;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Optional PostgreSQL Wire Protocol v3 TCP adapter backed by a {@link TinyDBServer}.
 *
 * <p>Supports Startup v3.0, {@code SSLRequest} ('N'), Simple Query ('Q'), Extended Query
 * ('P'/'B'/'D'/'E'/'C'/'S'), and Terminate ('X') so {@code psql} and standard PostgreSQL
 * drivers can talk directly to TinyDB.
 */
public final class PgWireServer implements AutoCloseable {

    private static final int BACKLOG = 128;
    private static final int MAX_STARTUP_LEN = 16 * 1024;
    private static final int MAX_PACKET_LEN = 16 * 1024 * 1024;
    private static final AtomicInteger NEXT_PID = new AtomicInteger(1000);
    private static final SecureRandom RNG = new SecureRandom();

    private final TinyDBServer backend;
    private final String host;
    private final ServerSocket serverSocket;
    private final int socketTimeoutMs;
    private final Semaphore connectionLimiter;
    private final ExecutorService executor;
    private final Set<Socket> activeSockets = ConcurrentHashMap.newKeySet();
    private final AtomicBoolean started = new AtomicBoolean(false);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private volatile Thread acceptThread;

    public PgWireServer(TinyDBServer backend, String host, int port, int maxConnections, int socketTimeoutMs)
            throws IOException {
        this.backend = Objects.requireNonNull(backend, "backend must not be null");
        this.host = (host == null || host.isBlank()) ? "127.0.0.1" : host;
        this.socketTimeoutMs = socketTimeoutMs;
        this.connectionLimiter = new Semaphore(Math.max(1, maxConnections), true);
        this.executor = Executors.newVirtualThreadPerTaskExecutor();
        this.serverSocket = new ServerSocket(port, BACKLOG, InetAddress.getByName(this.host));
    }

    public void start() {
        if (closed.get()) {
            throw new IllegalStateException("PgWireServer is closed");
        }
        if (started.compareAndSet(false, true)) {
            this.acceptThread = Thread.ofVirtual()
                    .name("tinydb-pg-accept-" + port())
                    .start(this::acceptLoop);
        }
    }

    public int port() {
        return serverSocket.getLocalPort();
    }

    public String host() {
        return host;
    }

    private void acceptLoop() {
        while (!closed.get()) {
            try {
                Socket socket = serverSocket.accept();
                if (closed.get()) {
                    closeQuietly(socket);
                    break;
                }
                if (!connectionLimiter.tryAcquire()) {
                    closeQuietly(socket);
                    continue;
                }
                activeSockets.add(socket);
                executor.execute(() -> handleClient(socket));
            } catch (SocketException e) {
                if (closed.get()) {
                    break;
                }
            } catch (IOException ignored) {
                if (closed.get()) {
                    break;
                }
            }
        }
    }

    private record NamedStmt(long stmtId, int paramCount, int[] paramOids, String sql) {
    }

    private record Portal(long stmtId, List<CellValue> params, String sql) {
    }

    private void handleClient(Socket socket) {
        TinyDBSession session = null;
        try {
            socket.setTcpNoDelay(true);
            if (socketTimeoutMs > 0) {
                socket.setSoTimeout(socketTimeoutMs);
            }
            DataInputStream in = new DataInputStream(new BufferedInputStream(socket.getInputStream(), 8192));
            OutputStream out = new BufferedOutputStream(socket.getOutputStream(), 8192);

            Map<String, String> startupParams = readStartupPacket(in, out);
            if (startupParams == null) {
                return;
            }

            session = backend.openDefaultSession();
            if (session == null) {
                PgWireCodec.writeErrorResponse(out, ErrorCodes.IO_ERROR, "No active database engine");
                out.flush();
                return;
            }

            String user = startupParams.getOrDefault("user", "");
            if (backend.isAuthRequired(socket)) {
                PgWireCodec.writeAuthCleartextPassword(out);
                out.flush();
                byte tag = in.readByte();
                int len = in.readInt();
                if (tag != 'p' || len < 4 || len > MAX_STARTUP_LEN) {
                    PgWireCodec.writeErrorResponse(out, "08P01", "Expected password message");
                    out.flush();
                    return;
                }
                byte[] pwBytes = in.readNBytes(len - 4);
                String password = PgWireCodec.readCString(pwBytes, new int[]{0});
                if (!backend.authenticatePgSession(session, user, password)) {
                    PgWireCodec.writeErrorResponse(out, "28P01", "Password authentication failed for user \"" + user + "\"");
                    out.flush();
                    return;
                }
            }

            PgWireCodec.writeAuthOk(out);
            PgWireCodec.writeParameterStatus(out, "server_version", "15.0 (TinyDB)");
            PgWireCodec.writeParameterStatus(out, "client_encoding", "UTF8");
            PgWireCodec.writeParameterStatus(out, "DateStyle", "ISO, MDY");
            PgWireCodec.writeBackendKeyData(out, NEXT_PID.incrementAndGet(), RNG.nextInt());
            PgWireCodec.writeReadyForQuery(out, (byte) 'I');

            Map<String, NamedStmt> namedStmts = new HashMap<>();
            Map<String, Portal> portals = new HashMap<>();
            boolean inExtendedError = false;

            while (!closed.get()) {
                int tagInt;
                try {
                    tagInt = in.read();
                } catch (EOFException e) {
                    break;
                }
                if (tagInt < 0) {
                    break;
                }
                byte tag = (byte) tagInt;
                int len = in.readInt();
                if (len < 4 || len > MAX_PACKET_LEN) {
                    PgWireCodec.writeErrorResponse(out, "08P01", "Invalid packet length: " + len);
                    PgWireCodec.writeReadyForQuery(out, txnStatus(session));
                    break;
                }
                byte[] body = (len > 4) ? in.readNBytes(len - 4) : new byte[0];

                if (tag == 'X') {
                    break;
                }

                // Per PostgreSQL spec: after an error in Extended Query mode, skip until Sync ('S').
                if (inExtendedError && tag != 'S' && tag != 'Q') {
                    continue;
                }

                switch (tag) {
                    case 'Q' -> {
                        inExtendedError = false;
                        handleSimpleQuery(session, out, body);
                    }
                    case 'P' -> {
                        if (!handleParse(session, out, body, namedStmts)) {
                            inExtendedError = true;
                        }
                    }
                    case 'B' -> {
                        if (!handleBind(out, body, namedStmts, portals)) {
                            inExtendedError = true;
                        }
                    }
                    case 'D' -> {
                        if (!handleDescribe(out, body, namedStmts, portals)) {
                            inExtendedError = true;
                        }
                    }
                    case 'E' -> {
                        if (!handleExecute(session, out, body, portals)) {
                            inExtendedError = true;
                        }
                    }
                    case 'C' -> {
                        if (!handleClose(session, out, body, namedStmts, portals)) {
                            inExtendedError = true;
                        }
                    }
                    case 'S' -> {
                        inExtendedError = false;
                        PgWireCodec.writeReadyForQuery(out, txnStatus(session));
                    }
                    case 'H' -> out.flush();
                    default -> {
                        PgWireCodec.writeErrorResponse(out, "0A000", "Unsupported PG message type: " + (char) tag);
                        inExtendedError = true;
                    }
                }
            }
        } catch (IOException | RuntimeException ignored) {
            // Normal disconnect or timeout.
        } finally {
            if (session != null) {
                backend.closeDefaultSession(session);
            }
            activeSockets.remove(socket);
            closeQuietly(socket);
            connectionLimiter.release();
        }
    }

    private static Map<String, String> readStartupPacket(DataInputStream in, OutputStream out) throws IOException {
        while (true) {
            int len = in.readInt();
            if (len < 8 || len > MAX_STARTUP_LEN) {
                return null;
            }
            int code = in.readInt();
            if (code == PgWireCodec.SSL_REQUEST_CODE) {
                out.write('N');
                out.flush();
                continue;
            }
            if (code != PgWireCodec.PROTOCOL_V3_CODE) {
                return null;
            }
            byte[] rest = in.readNBytes(len - 8);
            Map<String, String> params = new LinkedHashMap<>();
            int[] offset = {0};
            while (offset[0] < rest.length && rest[offset[0]] != 0) {
                String k = PgWireCodec.readCString(rest, offset);
                String v = PgWireCodec.readCString(rest, offset);
                params.put(k, v);
            }
            return params;
        }
    }

    private void handleSimpleQuery(TinyDBSession session, OutputStream out, byte[] body) throws IOException {
        String sql = PgWireCodec.readCString(body, new int[]{0}).trim();
        if (sql.isEmpty()) {
            PgWireCodec.writeEmptyQueryResponse(out);
            PgWireCodec.writeReadyForQuery(out, txnStatus(session));
            return;
        }

        // Graceful compatibility for psql / driver startup probes.
        String upper = sql.toUpperCase(Locale.ROOT);
        if (upper.startsWith("SET CLIENT_ENCODING")
                || upper.startsWith("SET EXTRA_FLOAT_DIGITS")
                || upper.startsWith("SET APPLICATION_NAME")
                || upper.startsWith("SET DATESTYLE")
                || upper.startsWith("SET TIME ZONE")) {
            PgWireCodec.writeCommandComplete(out, "SET");
            PgWireCodec.writeReadyForQuery(out, txnStatus(session));
            return;
        }
        if (upper.equals("SELECT VERSION()") || upper.equals("SELECT VERSION();")) {
            List<String> cols = List.of("version");
            List<List<CellValue>> rows = List.of(List.of(new CellValue.StringVal("PostgreSQL 15.0 (TinyDB 0.1.0)")));
            PgWireCodec.writeRowDescription(out, cols, rows);
            PgWireCodec.writeDataRow(out, rows.get(0));
            PgWireCodec.writeCommandComplete(out, "SELECT 1");
            PgWireCodec.writeReadyForQuery(out, txnStatus(session));
            return;
        }

        try {
            QueryResponse qr = session.execute(sql);
            emitQueryResponse(out, sql, qr);
        } catch (TinyDBNativeException e) {
            PgWireCodec.writeErrorResponse(out, e.errorCode(), e.getMessage());
        } catch (RuntimeException e) {
            PgWireCodec.writeErrorResponse(out, ErrorCodes.IO_ERROR, e.getMessage());
        }
        PgWireCodec.writeReadyForQuery(out, txnStatus(session));
    }

    private boolean handleParse(TinyDBSession session, OutputStream out, byte[] body,
                                Map<String, NamedStmt> namedStmts) throws IOException {
        try {
            int[] offset = {0};
            String stmtName = PgWireCodec.readCString(body, offset);
            String sql = PgWireCodec.readCString(body, offset);
            short numTypes = PgWireCodec.readInt16(body, offset);
            int[] oids = new int[numTypes];
            for (int i = 0; i < numTypes; i++) {
                oids[i] = PgWireCodec.readInt32(body, offset);
            }
            NamedStmt old = namedStmts.remove(stmtName);
            if (old != null) {
                try {
                    session.closePrepared(old.stmtId());
                } catch (RuntimeException ignored) {
                    // Best-effort cleanup.
                }
            }
            TinyDBSession.PreparedStatementInfo info = session.prepare(sql);
            namedStmts.put(stmtName, new NamedStmt(info.stmtId(), info.paramCount(), oids, sql));
            PgWireCodec.writeParseComplete(out);
            return true;
        } catch (TinyDBNativeException e) {
            PgWireCodec.writeErrorResponse(out, e.errorCode(), e.getMessage());
            return false;
        } catch (RuntimeException e) {
            PgWireCodec.writeErrorResponse(out, ErrorCodes.SYNTAX_ERROR, e.getMessage());
            return false;
        }
    }

    private boolean handleBind(OutputStream out, byte[] body, Map<String, NamedStmt> namedStmts,
                               Map<String, Portal> portals) throws IOException {
        try {
            int[] offset = {0};
            String portalName = PgWireCodec.readCString(body, offset);
            String stmtName = PgWireCodec.readCString(body, offset);
            NamedStmt stmt = namedStmts.get(stmtName);
            if (stmt == null) {
                PgWireCodec.writeErrorResponse(out, "26000", "Prepared statement does not exist: " + stmtName);
                return false;
            }
            short numParamFmts = PgWireCodec.readInt16(body, offset);
            short[] paramFmts = new short[numParamFmts];
            for (int i = 0; i < numParamFmts; i++) {
                paramFmts[i] = PgWireCodec.readInt16(body, offset);
            }
            short numParams = PgWireCodec.readInt16(body, offset);
            List<CellValue> params = new ArrayList<>(numParams);
            for (int i = 0; i < numParams; i++) {
                int paramLen = PgWireCodec.readInt32(body, offset);
                if (paramLen == -1) {
                    params.add(CellValue.NullVal.INSTANCE);
                } else {
                    byte[] valBytes = new byte[paramLen];
                    System.arraycopy(body, offset[0], valBytes, 0, paramLen);
                    offset[0] += paramLen;
                    short fmt = (numParamFmts == 1) ? paramFmts[0]
                            : (i < numParamFmts ? paramFmts[i] : 0);
                    int oid = (i < stmt.paramOids().length) ? stmt.paramOids()[i] : PgTypeOid.TEXT;
                    params.add(PgTypeOid.decodeParam(valBytes, fmt, oid));
                }
            }
            // Skip result format codes (we reply in text format = 0).
            portals.put(portalName, new Portal(stmt.stmtId(), params, stmt.sql()));
            PgWireCodec.writeBindComplete(out);
            return true;
        } catch (RuntimeException e) {
            PgWireCodec.writeErrorResponse(out, "22023", "Invalid Bind message: " + e.getMessage());
            return false;
        }
    }

    private boolean handleDescribe(OutputStream out, byte[] body, Map<String, NamedStmt> namedStmts,
                                   Map<String, Portal> portals) throws IOException {
        if (body.length < 1) {
            PgWireCodec.writeErrorResponse(out, "08P01", "Empty Describe message");
            return false;
        }
        byte kind = body[0];
        String name = PgWireCodec.readCString(body, new int[]{1});
        if (kind == 'S') {
            NamedStmt stmt = namedStmts.get(name);
            if (stmt == null) {
                PgWireCodec.writeErrorResponse(out, "26000", "Prepared statement does not exist: " + name);
                return false;
            }
            int[] oids = new int[stmt.paramCount()];
            for (int i = 0; i < oids.length; i++) {
                oids[i] = i < stmt.paramOids().length ? stmt.paramOids()[i] : PgTypeOid.TEXT;
            }
            PgWireCodec.writeParameterDescription(out, oids);
            PgWireCodec.writeNoData(out);
            return true;
        }
        if (kind == 'P') {
            if (!portals.containsKey(name)) {
                PgWireCodec.writeErrorResponse(out, "34000", "Portal does not exist: " + name);
                return false;
            }
            PgWireCodec.writeNoData(out);
            return true;
        }
        PgWireCodec.writeErrorResponse(out, "08P01", "Unknown Describe target: " + (char) kind);
        return false;
    }

    private boolean handleExecute(TinyDBSession session, OutputStream out, byte[] body,
                                  Map<String, Portal> portals) throws IOException {
        try {
            int[] offset = {0};
            String portalName = PgWireCodec.readCString(body, offset);
            Portal portal = portals.get(portalName);
            if (portal == null) {
                PgWireCodec.writeErrorResponse(out, "34000", "Portal does not exist: " + portalName);
                return false;
            }
            QueryResponse qr = session.executePrepared(portal.stmtId(), portal.params());
            emitQueryResponse(out, portal.sql(), qr);
            return true;
        } catch (TinyDBNativeException e) {
            PgWireCodec.writeErrorResponse(out, e.errorCode(), e.getMessage());
            return false;
        } catch (RuntimeException e) {
            PgWireCodec.writeErrorResponse(out, ErrorCodes.IO_ERROR, e.getMessage());
            return false;
        }
    }

    private boolean handleClose(TinyDBSession session, OutputStream out, byte[] body,
                                Map<String, NamedStmt> namedStmts, Map<String, Portal> portals)
            throws IOException {
        if (body.length < 1) {
            PgWireCodec.writeErrorResponse(out, "08P01", "Empty Close message");
            return false;
        }
        byte kind = body[0];
        String name = PgWireCodec.readCString(body, new int[]{1});
        if (kind == 'S') {
            NamedStmt removed = namedStmts.remove(name);
            if (removed != null) {
                try {
                    session.closePrepared(removed.stmtId());
                } catch (RuntimeException ignored) {
                    // Best-effort close.
                }
            }
        } else if (kind == 'P') {
            portals.remove(name);
        }
        PgWireCodec.writeCloseComplete(out);
        return true;
    }

    private static void emitQueryResponse(OutputStream out, String sql, QueryResponse qr) throws IOException {
        if (!qr.ok()) {
            PgWireCodec.writeErrorResponse(out, qr.errorCode(), qr.message());
            return;
        }
        if (!qr.columns().isEmpty()) {
            PgWireCodec.writeRowDescription(out, qr.columns(), qr.rows());
            for (List<CellValue> row : qr.rows()) {
                PgWireCodec.writeDataRow(out, row);
            }
            PgWireCodec.writeCommandComplete(out, "SELECT " + qr.rows().size());
        } else {
            String upper = sql.trim().toUpperCase(Locale.ROOT);
            String tag;
            if (upper.startsWith("INSERT")) {
                tag = "INSERT 0 " + qr.affectedRows();
            } else if (upper.startsWith("UPDATE")) {
                tag = "UPDATE " + qr.affectedRows();
            } else if (upper.startsWith("DELETE")) {
                tag = "DELETE " + qr.affectedRows();
            } else if (upper.startsWith("BEGIN")) {
                tag = "BEGIN";
            } else if (upper.startsWith("COMMIT")) {
                tag = "COMMIT";
            } else if (upper.startsWith("ROLLBACK")) {
                tag = "ROLLBACK";
            } else if (upper.startsWith("CREATE")) {
                tag = "CREATE";
            } else if (upper.startsWith("DROP")) {
                tag = "DROP";
            } else {
                tag = "OK";
            }
            PgWireCodec.writeCommandComplete(out, tag);
        }
    }

    private static byte txnStatus(TinyDBSession session) {
        try {
            return session.inTransaction() ? (byte) 'T' : (byte) 'I';
        } catch (RuntimeException e) {
            return (byte) 'I';
        }
    }

    @Override
    public void close() {
        if (!closed.compareAndSet(false, true)) {
            return;
        }
        closeQuietly(serverSocket);
        for (Socket s : activeSockets) {
            closeQuietly(s);
        }
        activeSockets.clear();
        Thread t = acceptThread;
        if (t != null) {
            try {
                t.join(2_000L);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
        executor.close();
    }

    private static void closeQuietly(AutoCloseable c) {
        try {
            c.close();
        } catch (Exception ignored) {
            // Best-effort close.
        }
    }
}

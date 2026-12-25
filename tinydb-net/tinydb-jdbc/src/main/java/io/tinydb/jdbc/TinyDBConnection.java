package io.tinydb.jdbc;

import io.tinydb.protocol.ErrorCodes;
import io.tinydb.protocol.Frame;
import io.tinydb.protocol.FrameCodec;
import io.tinydb.protocol.ProtocolCodec;
import io.tinydb.protocol.ProtocolMessage;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.sql.Array;
import java.sql.Blob;
import java.sql.CallableStatement;
import java.sql.Clob;
import java.sql.Connection;
import java.sql.DatabaseMetaData;
import java.sql.NClob;
import java.sql.PreparedStatement;
import java.sql.SQLClientInfoException;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.sql.SQLWarning;
import java.sql.SQLXML;
import java.sql.Savepoint;
import java.sql.Statement;
import java.sql.Struct;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Properties;
import java.util.concurrent.Executor;
import java.util.concurrent.locks.ReentrantLock;
import java.util.regex.Pattern;

/**
 * JDBC {@link Connection} backed by a TCP socket speaking the TinyDB binary wire protocol.
 */
public final class TinyDBConnection implements Connection {

    private static final Pattern VALID_IDENTIFIER = Pattern.compile("^[A-Za-z_][A-Za-z0-9_]*$");

    private final Socket socket;
    private final InputStream in;
    private final OutputStream out;
    private final int defaultSocketTimeoutMs;
    private final ReentrantLock ioLock = new ReentrantLock(true);

    private volatile boolean closed = false;
    private boolean autoCommit = true;
    private boolean inExplicitTransaction = false;
    private volatile int transactionIsolation = Connection.TRANSACTION_READ_COMMITTED;
    private int nextSavepointId = 1;

    private TinyDBConnection(Socket socket, int defaultSocketTimeoutMs) throws IOException {
        this.socket = socket;
        this.defaultSocketTimeoutMs = defaultSocketTimeoutMs;
        this.in = new BufferedInputStream(socket.getInputStream(), 8192);
        this.out = new BufferedOutputStream(socket.getOutputStream(), 8192);
    }

    static TinyDBConnection open(String host, int port, int connectTimeoutMs, int socketTimeoutMs)
            throws SQLException {
        Socket socket = new Socket();
        try {
            socket.connect(new InetSocketAddress(host, port), connectTimeoutMs);
            socket.setTcpNoDelay(true);
            if (socketTimeoutMs > 0) {
                socket.setSoTimeout(socketTimeoutMs);
            }
            return new TinyDBConnection(socket, socketTimeoutMs);
        } catch (IOException e) {
            try {
                socket.close();
            } catch (IOException ignored) {
                // Ignore secondary close error.
            }
            throw new SQLException("Failed to connect to TinyDB server at " + host + ":" + port, "08001", e);
        }
    }

    ProtocolMessage.Response executeSql(String sql) throws SQLException {
        Objects.requireNonNull(sql, "sql must not be null");
        ioLock.lock();
        try {
            ensureOpenLocked();
            String upperTrimmed = stripLeadingSqlComments(sql).toUpperCase(Locale.ROOT);
            boolean isRollbackEnd = upperTrimmed.startsWith("ROLLBACK")
                    && !upperTrimmed.startsWith("ROLLBACK TO");
            boolean isTxnControl = upperTrimmed.startsWith("BEGIN")
                    || upperTrimmed.startsWith("COMMIT")
                    || isRollbackEnd
                    || upperTrimmed.startsWith("SET TRANSACTION ISOLATION LEVEL");

            if (!autoCommit && !inExplicitTransaction && !isTxnControl) {
                ProtocolMessage.Response beginResp = sendAndReceiveLocked(new ProtocolMessage.QueryRequest("BEGIN;"));
                if (beginResp instanceof ProtocolMessage.ErrorResponse err) {
                    throw SqlStateMapper.toSqlException(err);
                }
                inExplicitTransaction = true;
            }

            ProtocolMessage.Response resp = sendAndReceiveLocked(new ProtocolMessage.QueryRequest(sql));
            if (resp instanceof ProtocolMessage.ErrorResponse err) {
                if (err.errorCode() == ErrorCodes.DEADLOCK
                        || err.errorCode() == ErrorCodes.TX_ABORTED
                        || err.errorCode() == ErrorCodes.SERIALIZATION_FAILURE) {
                    inExplicitTransaction = false;
                }
                throw SqlStateMapper.toSqlException(err);
            }

            if (upperTrimmed.startsWith("BEGIN")) {
                inExplicitTransaction = true;
            } else if (upperTrimmed.startsWith("COMMIT") || isRollbackEnd) {
                inExplicitTransaction = false;
            }
            return resp;
        } finally {
            ioLock.unlock();
        }
    }

    private static String stripLeadingSqlComments(String sql) {
        int i = 0;
        int n = sql.length();
        while (i < n) {
            while (i < n && Character.isWhitespace(sql.charAt(i))) {
                i++;
            }
            if (i + 1 < n && sql.charAt(i) == '-' && sql.charAt(i + 1) == '-') {
                i += 2;
                while (i < n && sql.charAt(i) != '\n') {
                    i++;
                }
                continue;
            }
            if (i + 1 < n && sql.charAt(i) == '/' && sql.charAt(i + 1) == '*') {
                int end = sql.indexOf("*/", i + 2);
                if (end < 0) {
                    return "";
                }
                i = end + 2;
                continue;
            }
            break;
        }
        return sql.substring(i);
    }

    private ProtocolMessage.Response sendAndReceiveLocked(ProtocolMessage.Request request) throws SQLException {
        try {
            Frame reqFrame = ProtocolCodec.encode(request);
            FrameCodec.writeFrame(out, reqFrame);
            Frame respFrame = FrameCodec.readFrame(in);
            return ProtocolCodec.decodeResponse(respFrame);
        } catch (IOException e) {
            // Poison and close socket on timeout or I/O error to prevent frame desynchronization.
            closed = true;
            try {
                socket.close();
            } catch (IOException ignored) {
                // Best-effort close.
            }
            throw new SQLException("I/O error communicating with TinyDB server: " + e.getMessage(), "08006", e);
        }
    }

    @Override
    public Statement createStatement() throws SQLException {
        ensureOpen();
        return new TinyDBStatement(this);
    }

    @Override
    public void setAutoCommit(boolean autoCommit) throws SQLException {
        ioLock.lock();
        try {
            ensureOpenLocked();
            if (this.autoCommit == autoCommit) {
                return;
            }
            if (autoCommit) {
                if (inExplicitTransaction) {
                    ProtocolMessage.Response resp = sendAndReceiveLocked(
                            new ProtocolMessage.QueryRequest("COMMIT;"));
                    if (resp instanceof ProtocolMessage.ErrorResponse err) {
                        throw SqlStateMapper.toSqlException(err);
                    }
                    inExplicitTransaction = false;
                }
                this.autoCommit = true;
            } else {
                this.autoCommit = false;
            }
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public boolean getAutoCommit() throws SQLException {
        ioLock.lock();
        try {
            ensureOpenLocked();
            return autoCommit;
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public void commit() throws SQLException {
        ioLock.lock();
        try {
            ensureOpenLocked();
            if (autoCommit) {
                throw new SQLException("Cannot call commit() when autoCommit is true", "25000");
            }
            if (inExplicitTransaction) {
                ProtocolMessage.Response resp = sendAndReceiveLocked(
                        new ProtocolMessage.QueryRequest("COMMIT;"));
                inExplicitTransaction = false;
                if (resp instanceof ProtocolMessage.ErrorResponse err) {
                    throw SqlStateMapper.toSqlException(err);
                }
            }
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public void rollback() throws SQLException {
        ioLock.lock();
        try {
            ensureOpenLocked();
            if (autoCommit) {
                throw new SQLException("Cannot call rollback() when autoCommit is true", "25000");
            }
            if (inExplicitTransaction) {
                ProtocolMessage.Response resp = sendAndReceiveLocked(
                        new ProtocolMessage.QueryRequest("ROLLBACK;"));
                inExplicitTransaction = false;
                if (resp instanceof ProtocolMessage.ErrorResponse err) {
                    throw SqlStateMapper.toSqlException(err);
                }
            }
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public void close() throws SQLException {
        ioLock.lock();
        try {
            if (closed) {
                return;
            }
            closed = true;
            try {
                if (inExplicitTransaction) {
                    inExplicitTransaction = false;
                    try {
                        Frame rb = ProtocolCodec.encode(new ProtocolMessage.QueryRequest("ROLLBACK;"));
                        FrameCodec.writeFrame(out, rb);
                        FrameCodec.readFrame(in);
                    } catch (IOException ignored) {
                        // Server also rolls back automatically on disconnect.
                    }
                }
                try {
                    Frame closeFrame = ProtocolCodec.encode(ProtocolMessage.CloseRequest.INSTANCE);
                    FrameCodec.writeFrame(out, closeFrame);
                } catch (IOException ignored) {
                    // Best-effort close notification.
                }
            } finally {
                try {
                    socket.close();
                } catch (IOException e) {
                    throw new SQLException("Failed to close TinyDB socket", "08006", e);
                }
            }
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public boolean isClosed() {
        return closed;
    }

    @Override
    public boolean isValid(int timeout) throws SQLException {
        if (timeout < 0) {
            throw new SQLException("timeout must be >= 0, got " + timeout, "22023");
        }
        if (closed) {
            return false;
        }
        ioLock.lock();
        try {
            if (closed || socket.isClosed()) {
                return false;
            }
            int previousTimeout = defaultSocketTimeoutMs;
            try {
                previousTimeout = socket.getSoTimeout();
                if (timeout > 0) {
                    socket.setSoTimeout(Math.multiplyExact(timeout, 1_000));
                }
                ProtocolMessage.Response resp = sendAndReceiveLocked(ProtocolMessage.PingRequest.INSTANCE);
                return resp instanceof ProtocolMessage.PongResponse;
            } catch (IOException | SQLException | ArithmeticException e) {
                return false;
            } finally {
                if (!socket.isClosed()) {
                    try {
                        socket.setSoTimeout(previousTimeout);
                    } catch (IOException ignored) {
                        // Socket may already be closed.
                    }
                }
            }
        } finally {
            ioLock.unlock();
        }
    }

    private void ensureOpen() throws SQLException {
        if (closed) {
            throw new SQLException("Connection is closed", "08003");
        }
    }

    private void ensureOpenLocked() throws SQLException {
        if (closed) {
            throw new SQLException("Connection is closed", "08003");
        }
    }

    // --- Unsupported / minimal optional JDBC methods ---

    @Override
    public PreparedStatement prepareStatement(String sql) throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareStatement is not supported");
    }

    @Override
    public CallableStatement prepareCall(String sql) throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareCall is not supported");
    }

    @Override
    public String nativeSQL(String sql) throws SQLException {
        ensureOpen();
        return sql;
    }

    @Override
    public DatabaseMetaData getMetaData() throws SQLException {
        throw new SQLFeatureNotSupportedException("getMetaData is not supported");
    }

    @Override
    public void setReadOnly(boolean readOnly) throws SQLException {
        throw new SQLFeatureNotSupportedException("setReadOnly is not supported");
    }

    @Override
    public boolean isReadOnly() throws SQLException {
        ensureOpen();
        return false;
    }

    @Override
    public void setCatalog(String catalog) throws SQLException {
        throw new SQLFeatureNotSupportedException("setCatalog is not supported");
    }

    @Override
    public String getCatalog() throws SQLException {
        ensureOpen();
        return null;
    }

    @Override
    public void setTransactionIsolation(int level) throws SQLException {
        String sqlLevel = switch (level) {
            case Connection.TRANSACTION_READ_COMMITTED -> "READ COMMITTED";
            case Connection.TRANSACTION_REPEATABLE_READ -> "REPEATABLE READ";
            case Connection.TRANSACTION_SERIALIZABLE -> "SERIALIZABLE";
            default -> throw new SQLFeatureNotSupportedException(
                    "Unsupported transaction isolation level: " + level);
        };

        ioLock.lock();
        try {
            ensureOpenLocked();
            ProtocolMessage.Response resp = sendAndReceiveLocked(
                    new ProtocolMessage.QueryRequest("SET TRANSACTION ISOLATION LEVEL " + sqlLevel + ";"));
            if (resp instanceof ProtocolMessage.ErrorResponse err) {
                throw SqlStateMapper.toSqlException(err);
            }
            this.transactionIsolation = level;
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public int getTransactionIsolation() throws SQLException {
        ensureOpen();
        return transactionIsolation;
    }

    @Override
    public SQLWarning getWarnings() throws SQLException {
        ensureOpen();
        return null;
    }

    @Override
    public void clearWarnings() throws SQLException {
        ensureOpen();
    }

    @Override
    public Statement createStatement(int resultSetType, int resultSetConcurrency) throws SQLException {
        throw new SQLFeatureNotSupportedException("Custom result set types are not supported");
    }

    @Override
    public PreparedStatement prepareStatement(String sql, int resultSetType, int resultSetConcurrency)
            throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareStatement is not supported");
    }

    @Override
    public CallableStatement prepareCall(String sql, int resultSetType, int resultSetConcurrency)
            throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareCall is not supported");
    }

    @Override
    public Map<String, Class<?>> getTypeMap() throws SQLException {
        throw new SQLFeatureNotSupportedException("getTypeMap is not supported");
    }

    @Override
    public void setTypeMap(Map<String, Class<?>> map) throws SQLException {
        throw new SQLFeatureNotSupportedException("setTypeMap is not supported");
    }

    @Override
    public void setHoldability(int holdability) throws SQLException {
        throw new SQLFeatureNotSupportedException("setHoldability is not supported");
    }

    @Override
    public int getHoldability() throws SQLException {
        ensureOpen();
        return java.sql.ResultSet.CLOSE_CURSORS_AT_COMMIT;
    }

    @Override
    public Savepoint setSavepoint() throws SQLException {
        ioLock.lock();
        try {
            ensureOpenLocked();
            ensureInManualTransactionLocked("Cannot set savepoint in auto-commit mode");
            int id = nextSavepointId++;
            String sqlName = "tinydb_sp_" + id;
            executeSavepointCommandLocked("SAVEPOINT " + sqlName + ";");
            return new TinyDBSavepoint(id, null, sqlName);
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public Savepoint setSavepoint(String name) throws SQLException {
        if (name == null || !VALID_IDENTIFIER.matcher(name).matches()) {
            throw new SQLException("Invalid savepoint name: " + name, "42602");
        }
        ioLock.lock();
        try {
            ensureOpenLocked();
            ensureInManualTransactionLocked("Cannot set savepoint in auto-commit mode");
            executeSavepointCommandLocked("SAVEPOINT " + name + ";");
            return new TinyDBSavepoint(-1, name, name);
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public void rollback(Savepoint savepoint) throws SQLException {
        TinyDBSavepoint sp = requireTinyDBSavepoint(savepoint);
        ioLock.lock();
        try {
            ensureOpenLocked();
            if (autoCommit) {
                throw new SQLException("Cannot rollback to savepoint in auto-commit mode", "25000");
            }
            executeSavepointCommandLocked("ROLLBACK TO SAVEPOINT " + sp.sqlName() + ";");
        } finally {
            ioLock.unlock();
        }
    }

    @Override
    public void releaseSavepoint(Savepoint savepoint) throws SQLException {
        TinyDBSavepoint sp = requireTinyDBSavepoint(savepoint);
        ioLock.lock();
        try {
            ensureOpenLocked();
            if (autoCommit) {
                throw new SQLException("Cannot release savepoint in auto-commit mode", "25000");
            }
            executeSavepointCommandLocked("RELEASE SAVEPOINT " + sp.sqlName() + ";");
        } finally {
            ioLock.unlock();
        }
    }

    private void ensureInManualTransactionLocked(String autoCommitErrMsg) throws SQLException {
        if (autoCommit) {
            throw new SQLException(autoCommitErrMsg, "25000");
        }
        if (!inExplicitTransaction) {
            ProtocolMessage.Response beginResp = sendAndReceiveLocked(new ProtocolMessage.QueryRequest("BEGIN;"));
            if (beginResp instanceof ProtocolMessage.ErrorResponse err) {
                throw SqlStateMapper.toSqlException(err);
            }
            inExplicitTransaction = true;
        }
    }

    private void executeSavepointCommandLocked(String sql) throws SQLException {
        ProtocolMessage.Response resp = sendAndReceiveLocked(new ProtocolMessage.QueryRequest(sql));
        if (resp instanceof ProtocolMessage.ErrorResponse err) {
            throw SqlStateMapper.toSqlException(err);
        }
    }

    private static TinyDBSavepoint requireTinyDBSavepoint(Savepoint savepoint) throws SQLException {
        if (!(savepoint instanceof TinyDBSavepoint sp)) {
            throw new SQLException("Foreign or null Savepoint is not supported", "0A000");
        }
        return sp;
    }

    private record TinyDBSavepoint(int id, String name, String sqlName) implements Savepoint {
        @Override
        public int getSavepointId() throws SQLException {
            if (name != null) {
                throw new SQLException("Named savepoint does not have an ID");
            }
            return id;
        }

        @Override
        public String getSavepointName() throws SQLException {
            if (name == null) {
                throw new SQLException("Unnamed savepoint does not have a name");
            }
            return name;
        }
    }

    @Override
    public Statement createStatement(int resultSetType, int resultSetConcurrency, int resultSetHoldability)
            throws SQLException {
        throw new SQLFeatureNotSupportedException("Custom result set holdability is not supported");
    }

    @Override
    public PreparedStatement prepareStatement(String sql, int resultSetType, int resultSetConcurrency,
                                              int resultSetHoldability) throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareStatement is not supported");
    }

    @Override
    public CallableStatement prepareCall(String sql, int resultSetType, int resultSetConcurrency,
                                         int resultSetHoldability) throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareCall is not supported");
    }

    @Override
    public PreparedStatement prepareStatement(String sql, int autoGeneratedKeys) throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareStatement is not supported");
    }

    @Override
    public PreparedStatement prepareStatement(String sql, int[] columnIndexes) throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareStatement is not supported");
    }

    @Override
    public PreparedStatement prepareStatement(String sql, String[] columnNames) throws SQLException {
        throw new SQLFeatureNotSupportedException("prepareStatement is not supported");
    }

    @Override
    public Clob createClob() throws SQLException {
        throw new SQLFeatureNotSupportedException("createClob is not supported");
    }

    @Override
    public Blob createBlob() throws SQLException {
        throw new SQLFeatureNotSupportedException("createBlob is not supported");
    }

    @Override
    public NClob createNClob() throws SQLException {
        throw new SQLFeatureNotSupportedException("createNClob is not supported");
    }

    @Override
    public SQLXML createSQLXML() throws SQLException {
        throw new SQLFeatureNotSupportedException("createSQLXML is not supported");
    }

    @Override
    public void setClientInfo(String name, String value) throws SQLClientInfoException {
        throw new SQLClientInfoException("setClientInfo is not supported", Map.of());
    }

    @Override
    public void setClientInfo(Properties properties) throws SQLClientInfoException {
        throw new SQLClientInfoException("setClientInfo is not supported", Map.of());
    }

    @Override
    public String getClientInfo(String name) throws SQLException {
        ensureOpen();
        return null;
    }

    @Override
    public Properties getClientInfo() throws SQLException {
        ensureOpen();
        return new Properties();
    }

    @Override
    public Array createArrayOf(String typeName, Object[] elements) throws SQLException {
        throw new SQLFeatureNotSupportedException("createArrayOf is not supported");
    }

    @Override
    public Struct createStruct(String typeName, Object[] attributes) throws SQLException {
        throw new SQLFeatureNotSupportedException("createStruct is not supported");
    }

    @Override
    public void setSchema(String schema) throws SQLException {
        throw new SQLFeatureNotSupportedException("setSchema is not supported");
    }

    @Override
    public String getSchema() throws SQLException {
        ensureOpen();
        return null;
    }

    @Override
    public void abort(Executor executor) throws SQLException {
        close();
    }

    @Override
    public void setNetworkTimeout(Executor executor, int milliseconds) throws SQLException {
        throw new SQLFeatureNotSupportedException("setNetworkTimeout is not supported");
    }

    @Override
    public int getNetworkTimeout() throws SQLException {
        ensureOpen();
        return defaultSocketTimeoutMs;
    }

    @Override
    public <T> T unwrap(Class<T> iface) throws SQLException {
        if (iface.isInstance(this)) {
            return iface.cast(this);
        }
        throw new SQLException("Not a wrapper for " + iface.getName());
    }

    @Override
    public boolean isWrapperFor(Class<?> iface) {
        return iface.isInstance(this);
    }
}

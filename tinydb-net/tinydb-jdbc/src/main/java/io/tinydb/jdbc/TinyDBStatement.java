package io.tinydb.jdbc;

import io.tinydb.protocol.ProtocolMessage;

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.sql.SQLWarning;
import java.sql.Statement;
import java.util.Objects;

/**
 * JDBC {@link Statement} implementation for TinyDB-Net.
 */
public final class TinyDBStatement implements Statement {

    private final TinyDBConnection connection;
    private TinyDBResultSet currentResultSet;
    private int updateCount = -1;
    private boolean closed = false;

    TinyDBStatement(TinyDBConnection connection) {
        this.connection = Objects.requireNonNull(connection, "connection must not be null");
    }

    @Override
    public ResultSet executeQuery(String sql) throws SQLException {
        ensureOpen();
        closeCurrentResultSet();
        ProtocolMessage.Response response = connection.executeSql(sql);
        if (response instanceof ProtocolMessage.ResultSetResponse rs) {
            this.updateCount = -1;
            this.currentResultSet = new TinyDBResultSet(this, rs);
            return this.currentResultSet;
        }
        throw new SQLException("SQL statement did not return a ResultSet", "07000");
    }

    @Override
    public int executeUpdate(String sql) throws SQLException {
        ensureOpen();
        closeCurrentResultSet();
        ProtocolMessage.Response response = connection.executeSql(sql);
        if (response instanceof ProtocolMessage.UpdateOkResponse upd) {
            this.updateCount = (int) Math.min(upd.affectedRows(), Integer.MAX_VALUE);
            return this.updateCount;
        }
        throw new SQLException("SQL statement returned a ResultSet instead of an update count", "07000");
    }

    @Override
    public boolean execute(String sql) throws SQLException {
        ensureOpen();
        closeCurrentResultSet();
        ProtocolMessage.Response response = connection.executeSql(sql);
        if (response instanceof ProtocolMessage.ResultSetResponse rs) {
            this.updateCount = -1;
            this.currentResultSet = new TinyDBResultSet(this, rs);
            return true;
        }
        if (response instanceof ProtocolMessage.UpdateOkResponse upd) {
            this.updateCount = (int) Math.min(upd.affectedRows(), Integer.MAX_VALUE);
            return false;
        }
        throw new SQLException("Unexpected protocol response: " + response, "HY000");
    }

    @Override
    public ResultSet getResultSet() throws SQLException {
        ensureOpen();
        return currentResultSet;
    }

    @Override
    public int getUpdateCount() throws SQLException {
        ensureOpen();
        return updateCount;
    }

    @Override
    public boolean getMoreResults() throws SQLException {
        ensureOpen();
        closeCurrentResultSet();
        updateCount = -1;
        return false;
    }

    @Override
    public Connection getConnection() throws SQLException {
        ensureOpen();
        return connection;
    }

    @Override
    public void close() throws SQLException {
        if (closed) {
            return;
        }
        closed = true;
        closeCurrentResultSet();
        updateCount = -1;
    }

    @Override
    public boolean isClosed() {
        return closed;
    }

    private void ensureOpen() throws SQLException {
        if (closed) {
            throw new SQLException("Statement is closed", "08003");
        }
        if (connection.isClosed()) {
            throw new SQLException("Connection is closed", "08003");
        }
    }

    private void closeCurrentResultSet() throws SQLException {
        if (currentResultSet != null) {
            currentResultSet.close();
            currentResultSet = null;
        }
    }

    // --- Unsupported / minimal optional JDBC methods ---

    @Override
    public int getMaxFieldSize() throws SQLException {
        ensureOpen();
        return 0;
    }

    @Override
    public void setMaxFieldSize(int max) throws SQLException {
        throw new SQLFeatureNotSupportedException("setMaxFieldSize is not supported");
    }

    @Override
    public int getMaxRows() throws SQLException {
        ensureOpen();
        return 0;
    }

    @Override
    public void setMaxRows(int max) throws SQLException {
        throw new SQLFeatureNotSupportedException("setMaxRows is not supported");
    }

    @Override
    public void setEscapeProcessing(boolean enable) throws SQLException {
        throw new SQLFeatureNotSupportedException("setEscapeProcessing is not supported");
    }

    @Override
    public int getQueryTimeout() throws SQLException {
        ensureOpen();
        return 0;
    }

    @Override
    public void setQueryTimeout(int seconds) throws SQLException {
        throw new SQLFeatureNotSupportedException("setQueryTimeout is not supported");
    }

    @Override
    public void cancel() throws SQLException {
        throw new SQLFeatureNotSupportedException("cancel is not supported");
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
    public void setCursorName(String name) throws SQLException {
        throw new SQLFeatureNotSupportedException("setCursorName is not supported");
    }

    @Override
    public void setFetchDirection(int direction) throws SQLException {
        ensureOpen();
        if (direction != ResultSet.FETCH_FORWARD) {
            throw new SQLFeatureNotSupportedException("Only FETCH_FORWARD is supported");
        }
    }

    @Override
    public int getFetchDirection() throws SQLException {
        ensureOpen();
        return ResultSet.FETCH_FORWARD;
    }

    @Override
    public void setFetchSize(int rows) throws SQLException {
        ensureOpen();
        if (rows < 0) {
            throw new SQLException("Fetch size must be >= 0", "22023");
        }
    }

    @Override
    public int getFetchSize() throws SQLException {
        ensureOpen();
        return 0;
    }

    @Override
    public int getResultSetConcurrency() throws SQLException {
        ensureOpen();
        return ResultSet.CONCUR_READ_ONLY;
    }

    @Override
    public int getResultSetType() throws SQLException {
        ensureOpen();
        return ResultSet.TYPE_FORWARD_ONLY;
    }

    @Override
    public void addBatch(String sql) throws SQLException {
        throw new SQLFeatureNotSupportedException("Batch execution is not supported");
    }

    @Override
    public void clearBatch() throws SQLException {
        throw new SQLFeatureNotSupportedException("Batch execution is not supported");
    }

    @Override
    public int[] executeBatch() throws SQLException {
        throw new SQLFeatureNotSupportedException("Batch execution is not supported");
    }

    @Override
    public boolean getMoreResults(int current) throws SQLException {
        throw new SQLFeatureNotSupportedException("getMoreResults(int) is not supported");
    }

    @Override
    public ResultSet getGeneratedKeys() throws SQLException {
        throw new SQLFeatureNotSupportedException("getGeneratedKeys is not supported");
    }

    @Override
    public int executeUpdate(String sql, int autoGeneratedKeys) throws SQLException {
        throw new SQLFeatureNotSupportedException("autoGeneratedKeys is not supported");
    }

    @Override
    public int executeUpdate(String sql, int[] columnIndexes) throws SQLException {
        throw new SQLFeatureNotSupportedException("columnIndexes is not supported");
    }

    @Override
    public int executeUpdate(String sql, String[] columnNames) throws SQLException {
        throw new SQLFeatureNotSupportedException("columnNames is not supported");
    }

    @Override
    public boolean execute(String sql, int autoGeneratedKeys) throws SQLException {
        throw new SQLFeatureNotSupportedException("autoGeneratedKeys is not supported");
    }

    @Override
    public boolean execute(String sql, int[] columnIndexes) throws SQLException {
        throw new SQLFeatureNotSupportedException("columnIndexes is not supported");
    }

    @Override
    public boolean execute(String sql, String[] columnNames) throws SQLException {
        throw new SQLFeatureNotSupportedException("columnNames is not supported");
    }

    @Override
    public int getResultSetHoldability() throws SQLException {
        ensureOpen();
        return ResultSet.CLOSE_CURSORS_AT_COMMIT;
    }

    @Override
    public void setPoolable(boolean poolable) throws SQLException {
        throw new SQLFeatureNotSupportedException("setPoolable is not supported");
    }

    @Override
    public boolean isPoolable() throws SQLException {
        ensureOpen();
        return false;
    }

    @Override
    public void closeOnCompletion() throws SQLException {
        throw new SQLFeatureNotSupportedException("closeOnCompletion is not supported");
    }

    @Override
    public boolean isCloseOnCompletion() throws SQLException {
        ensureOpen();
        return false;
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

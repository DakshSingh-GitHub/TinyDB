package io.tinydb.jdbc;

import io.tinydb.protocol.ProtocolMessage;
import io.tinydb.protocol.WireValue;

import java.io.InputStream;
import java.io.Reader;
import java.math.BigDecimal;
import java.net.URL;
import java.sql.Array;
import java.sql.BatchUpdateException;
import java.sql.Blob;
import java.sql.Clob;
import java.sql.Date;
import java.sql.NClob;
import java.sql.ParameterMetaData;
import java.sql.PreparedStatement;
import java.sql.Ref;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.RowId;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.sql.SQLXML;
import java.sql.Statement;
import java.sql.Time;
import java.sql.Timestamp;
import java.time.Instant;
import java.time.LocalDate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Calendar;
import java.util.List;

/**
 * Server-side {@link PreparedStatement} implementation backed by TinyDB binary protocol
 * {@code PREPARE_STMT} / {@code EXEC_PREPARED} / {@code CLOSE_STMT}.
 */
public final class TinyDBPreparedStatement extends TinyDBStatement implements PreparedStatement {

    private final String sql;
    private final long stmtId;
    private final int paramCount;
    private final boolean returnGeneratedKeys;
    private final WireValue[] params;
    private final List<List<WireValue>> batchParams = new ArrayList<>();

    TinyDBPreparedStatement(TinyDBConnection connection, String sql, boolean returnGeneratedKeys)
            throws SQLException {
        super(connection);
        if (sql == null) {
            throw new SQLException("SQL must not be null", "42601");
        }
        this.returnGeneratedKeys = returnGeneratedKeys;
        this.sql = returnGeneratedKeys ? appendReturningIfMissing(sql) : sql;
        ProtocolMessage.StmtPreparedResponse resp = connection.prepareOnServer(this.sql);
        this.stmtId = resp.stmtId();
        this.paramCount = resp.paramCount();
        this.params = new WireValue[this.paramCount];
    }

    private void checkParamIndex(int parameterIndex) throws SQLException {
        ensureOpen();
        if (parameterIndex < 1 || parameterIndex > paramCount) {
            throw new SQLException(
                    "Parameter index out of range: " + parameterIndex + " (1.." + paramCount + ")",
                    "07009");
        }
    }

    private List<WireValue> snapshotBoundParams() throws SQLException {
        List<WireValue> list = new ArrayList<>(paramCount);
        for (int i = 0; i < paramCount; i++) {
            if (params[i] == null) {
                throw new SQLException("No value specified for parameter " + (i + 1), "07001");
            }
            list.add(params[i]);
        }
        return list;
    }

    @Override
    public ResultSet executeQuery() throws SQLException {
        ensureOpen();
        closeCurrentResultSet();
        closeGeneratedKeysResultSet();
        List<WireValue> bound = snapshotBoundParams();
        ProtocolMessage.Response resp = connection.executePreparedOnServer(stmtId, bound, sql);
        if (resp instanceof ProtocolMessage.ResultSetResponse rs) {
            this.updateCount = -1;
            this.currentResultSet = new TinyDBResultSet(this, rs);
            return this.currentResultSet;
        }
        throw new SQLException("Prepared statement did not return a ResultSet", "07000");
    }

    @Override
    public int executeUpdate() throws SQLException {
        ensureOpen();
        closeCurrentResultSet();
        closeGeneratedKeysResultSet();
        List<WireValue> bound = snapshotBoundParams();
        ProtocolMessage.Response resp = connection.executePreparedOnServer(stmtId, bound, sql);
        if (resp instanceof ProtocolMessage.UpdateOkResponse upd) {
            this.updateCount = (int) Math.min(upd.affectedRows(), Integer.MAX_VALUE);
            return this.updateCount;
        }
        if (returnGeneratedKeys && resp instanceof ProtocolMessage.ResultSetResponse rs) {
            this.generatedKeysResultSet = new TinyDBResultSet(this, rs);
            this.updateCount = rs.rows().size();
            return this.updateCount;
        }
        throw new SQLException("Prepared statement returned a ResultSet instead of an update count", "07000");
    }

    @Override
    public boolean execute() throws SQLException {
        ensureOpen();
        closeCurrentResultSet();
        closeGeneratedKeysResultSet();
        List<WireValue> bound = snapshotBoundParams();
        ProtocolMessage.Response resp = connection.executePreparedOnServer(stmtId, bound, sql);
        if (resp instanceof ProtocolMessage.ResultSetResponse rs) {
            if (returnGeneratedKeys && !isSelectQuery(sql)) {
                this.generatedKeysResultSet = new TinyDBResultSet(this, rs);
                this.updateCount = rs.rows().size();
                return false;
            }
            this.updateCount = -1;
            this.currentResultSet = new TinyDBResultSet(this, rs);
            return true;
        }
        if (resp instanceof ProtocolMessage.UpdateOkResponse upd) {
            this.updateCount = (int) Math.min(upd.affectedRows(), Integer.MAX_VALUE);
            return false;
        }
        throw new SQLException("Unexpected protocol response: " + resp, "HY000");
    }

    @Override
    public void addBatch() throws SQLException {
        ensureOpen();
        batchParams.add(snapshotBoundParams());
    }

    @Override
    public void clearBatch() throws SQLException {
        ensureOpen();
        batchParams.clear();
        super.clearBatch();
    }

    @Override
    public int[] executeBatch() throws SQLException {
        ensureOpen();
        if (batchParams.isEmpty()) {
            return super.executeBatch();
        }
        int[] counts = new int[batchParams.size()];
        int executed = 0;
        try {
            for (List<WireValue> bound : batchParams) {
                ProtocolMessage.Response resp = connection.executePreparedOnServer(stmtId, bound, sql);
                if (resp instanceof ProtocolMessage.UpdateOkResponse upd) {
                    counts[executed] = (int) Math.min(upd.affectedRows(), Integer.MAX_VALUE);
                } else {
                    counts[executed] = Statement.SUCCESS_NO_INFO;
                }
                executed++;
            }
            return counts;
        } catch (SQLException err) {
            int[] partial = Arrays.copyOf(counts, executed);
            throw new BatchUpdateException(err.getMessage(), err.getSQLState(), err.getErrorCode(), partial, err);
        } finally {
            batchParams.clear();
        }
    }

    @Override
    public void clearParameters() throws SQLException {
        ensureOpen();
        Arrays.fill(params, null);
    }

    @Override
    public void close() throws SQLException {
        if (closed) {
            return;
        }
        batchParams.clear();
        try {
            connection.closePreparedOnServer(stmtId);
        } catch (SQLException ignored) {
            // Best-effort server statement close.
        }
        super.close();
    }

    // --- Parameter setters ---

    @Override
    public void setNull(int parameterIndex, int sqlType) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = WireValue.NullValue.INSTANCE;
    }

    @Override
    public void setNull(int parameterIndex, int sqlType, String typeName) throws SQLException {
        setNull(parameterIndex, sqlType);
    }

    @Override
    public void setBoolean(int parameterIndex, boolean x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = new WireValue.BoolValue(x);
    }

    @Override
    public void setByte(int parameterIndex, byte x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = new WireValue.IntValue(x);
    }

    @Override
    public void setShort(int parameterIndex, short x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = new WireValue.IntValue(x);
    }

    @Override
    public void setInt(int parameterIndex, int x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = new WireValue.IntValue(x);
    }

    @Override
    public void setLong(int parameterIndex, long x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = new WireValue.IntValue(x);
    }

    @Override
    public void setFloat(int parameterIndex, float x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = new WireValue.DoubleValue(x);
    }

    @Override
    public void setDouble(int parameterIndex, double x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = new WireValue.DoubleValue(x);
    }

    @Override
    public void setBigDecimal(int parameterIndex, BigDecimal x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = (x == null)
                ? WireValue.NullValue.INSTANCE
                : new WireValue.NumericValue(x.toPlainString());
    }

    @Override
    public void setString(int parameterIndex, String x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = (x == null)
                ? WireValue.NullValue.INSTANCE
                : new WireValue.StringValue(x);
    }

    @Override
    public void setBytes(int parameterIndex, byte[] x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = (x == null)
                ? WireValue.NullValue.INSTANCE
                : new WireValue.BlobValue(x);
    }

    @Override
    public void setDate(int parameterIndex, Date x) throws SQLException {
        checkParamIndex(parameterIndex);
        params[parameterIndex - 1] = (x == null)
                ? WireValue.NullValue.INSTANCE
                : new WireValue.DateValue((int) x.toLocalDate().toEpochDay());
    }

    @Override
    public void setDate(int parameterIndex, Date x, Calendar cal) throws SQLException {
        setDate(parameterIndex, x);
    }

    @Override
    public void setTimestamp(int parameterIndex, Timestamp x) throws SQLException {
        checkParamIndex(parameterIndex);
        if (x == null) {
            params[parameterIndex - 1] = WireValue.NullValue.INSTANCE;
        } else {
            Instant inst = x.toInstant();
            long micros = inst.getEpochSecond() * 1_000_000L + inst.getNano() / 1_000L;
            params[parameterIndex - 1] = new WireValue.TimestampValue(micros);
        }
    }

    @Override
    public void setTimestamp(int parameterIndex, Timestamp x, Calendar cal) throws SQLException {
        setTimestamp(parameterIndex, x);
    }

    @Override
    public void setObject(int parameterIndex, Object x) throws SQLException {
        checkParamIndex(parameterIndex);
        switch (x) {
            case null -> params[parameterIndex - 1] = WireValue.NullValue.INSTANCE;
            case Boolean b -> params[parameterIndex - 1] = new WireValue.BoolValue(b);
            case Byte b -> params[parameterIndex - 1] = new WireValue.IntValue(b);
            case Short s -> params[parameterIndex - 1] = new WireValue.IntValue(s);
            case Integer i -> params[parameterIndex - 1] = new WireValue.IntValue(i);
            case Long l -> params[parameterIndex - 1] = new WireValue.IntValue(l);
            case Float f -> params[parameterIndex - 1] = new WireValue.DoubleValue(f);
            case Double d -> params[parameterIndex - 1] = new WireValue.DoubleValue(d);
            case BigDecimal bd -> params[parameterIndex - 1] = new WireValue.DoubleValue(bd.doubleValue());
            case String s -> params[parameterIndex - 1] = new WireValue.StringValue(s);
            case byte[] bytes -> params[parameterIndex - 1] = new WireValue.BlobValue(bytes);
            case Date dt -> params[parameterIndex - 1] = new WireValue.DateValue((int) dt.toLocalDate().toEpochDay());
            case LocalDate ld -> params[parameterIndex - 1] = new WireValue.DateValue((int) ld.toEpochDay());
            case Timestamp ts -> setTimestamp(parameterIndex, ts);
            case Instant inst -> {
                long micros = inst.getEpochSecond() * 1_000_000L + inst.getNano() / 1_000L;
                params[parameterIndex - 1] = new WireValue.TimestampValue(micros);
            }
            default -> throw new SQLException("Unsupported parameter object type: " + x.getClass().getName(), "07006");
        }
    }

    @Override
    public void setObject(int parameterIndex, Object x, int targetSqlType) throws SQLException {
        if (x == null) {
            setNull(parameterIndex, targetSqlType);
        } else {
            setObject(parameterIndex, x);
        }
    }

    @Override
    public void setObject(int parameterIndex, Object x, int targetSqlType, int scaleOrLength) throws SQLException {
        setObject(parameterIndex, x, targetSqlType);
    }

    @Override
    public ResultSetMetaData getMetaData() throws SQLException {
        ensureOpen();
        return currentResultSet != null ? currentResultSet.getMetaData() : null;
    }

    @Override
    public ParameterMetaData getParameterMetaData() throws SQLException {
        ensureOpen();
        return new ParameterMetaData() {
            @Override
            public int getParameterCount() {
                return paramCount;
            }

            @Override
            public int isNullable(int param) {
                return parameterNullableUnknown;
            }

            @Override
            public boolean isSigned(int param) {
                return true;
            }

            @Override
            public int getPrecision(int param) {
                return 0;
            }

            @Override
            public int getScale(int param) {
                return 0;
            }

            @Override
            public int getParameterType(int param) {
                return java.sql.Types.OTHER;
            }

            @Override
            public String getParameterTypeName(int param) {
                return "UNKNOWN";
            }

            @Override
            public String getParameterClassName(int param) {
                return Object.class.getName();
            }

            @Override
            public int getParameterMode(int param) {
                return parameterModeIn;
            }

            @Override
            public <T> T unwrap(Class<T> iface) throws SQLException {
                throw new SQLException("Not a wrapper for " + iface.getName());
            }

            @Override
            public boolean isWrapperFor(Class<?> iface) {
                return false;
            }
        };
    }

    // --- Unsupported optional setters ---

    @Override public void setTime(int parameterIndex, Time x) throws SQLException { throw new SQLFeatureNotSupportedException("setTime not supported"); }
    @Override public void setTime(int parameterIndex, Time x, Calendar cal) throws SQLException { throw new SQLFeatureNotSupportedException("setTime not supported"); }
    @Override public void setAsciiStream(int parameterIndex, InputStream x, int length) throws SQLException { throw new SQLFeatureNotSupportedException("setAsciiStream not supported"); }
    @Override @Deprecated public void setUnicodeStream(int parameterIndex, InputStream x, int length) throws SQLException { throw new SQLFeatureNotSupportedException("setUnicodeStream not supported"); }
    @Override public void setBinaryStream(int parameterIndex, InputStream x, int length) throws SQLException { throw new SQLFeatureNotSupportedException("setBinaryStream not supported"); }
    @Override public void setCharacterStream(int parameterIndex, Reader reader, int length) throws SQLException { throw new SQLFeatureNotSupportedException("setCharacterStream not supported"); }
    @Override public void setRef(int parameterIndex, Ref x) throws SQLException { throw new SQLFeatureNotSupportedException("setRef not supported"); }
    @Override public void setBlob(int parameterIndex, Blob x) throws SQLException { throw new SQLFeatureNotSupportedException("setBlob not supported"); }
    @Override public void setClob(int parameterIndex, Clob x) throws SQLException { throw new SQLFeatureNotSupportedException("setClob not supported"); }
    @Override public void setArray(int parameterIndex, Array x) throws SQLException { throw new SQLFeatureNotSupportedException("setArray not supported"); }
    @Override public void setURL(int parameterIndex, URL x) throws SQLException { throw new SQLFeatureNotSupportedException("setURL not supported"); }
    @Override public void setRowId(int parameterIndex, RowId x) throws SQLException { throw new SQLFeatureNotSupportedException("setRowId not supported"); }
    @Override public void setNString(int parameterIndex, String value) throws SQLException { setString(parameterIndex, value); }
    @Override public void setNCharacterStream(int parameterIndex, Reader value, long length) throws SQLException { throw new SQLFeatureNotSupportedException("setNCharacterStream not supported"); }
    @Override public void setNClob(int parameterIndex, NClob value) throws SQLException { throw new SQLFeatureNotSupportedException("setNClob not supported"); }
    @Override public void setClob(int parameterIndex, Reader reader, long length) throws SQLException { throw new SQLFeatureNotSupportedException("setClob not supported"); }
    @Override public void setBlob(int parameterIndex, InputStream inputStream, long length) throws SQLException { throw new SQLFeatureNotSupportedException("setBlob not supported"); }
    @Override public void setNClob(int parameterIndex, Reader reader, long length) throws SQLException { throw new SQLFeatureNotSupportedException("setNClob not supported"); }
    @Override public void setSQLXML(int parameterIndex, SQLXML xmlObject) throws SQLException { throw new SQLFeatureNotSupportedException("setSQLXML not supported"); }
    @Override public void setAsciiStream(int parameterIndex, InputStream x, long length) throws SQLException { throw new SQLFeatureNotSupportedException("setAsciiStream not supported"); }
    @Override public void setBinaryStream(int parameterIndex, InputStream x, long length) throws SQLException { throw new SQLFeatureNotSupportedException("setBinaryStream not supported"); }
    @Override public void setCharacterStream(int parameterIndex, Reader reader, long length) throws SQLException { throw new SQLFeatureNotSupportedException("setCharacterStream not supported"); }
    @Override public void setAsciiStream(int parameterIndex, InputStream x) throws SQLException { throw new SQLFeatureNotSupportedException("setAsciiStream not supported"); }
    @Override public void setBinaryStream(int parameterIndex, InputStream x) throws SQLException { throw new SQLFeatureNotSupportedException("setBinaryStream not supported"); }
    @Override public void setCharacterStream(int parameterIndex, Reader reader) throws SQLException { throw new SQLFeatureNotSupportedException("setCharacterStream not supported"); }
    @Override public void setNCharacterStream(int parameterIndex, Reader value) throws SQLException { throw new SQLFeatureNotSupportedException("setNCharacterStream not supported"); }
    @Override public void setClob(int parameterIndex, Reader reader) throws SQLException { throw new SQLFeatureNotSupportedException("setClob not supported"); }
    @Override public void setBlob(int parameterIndex, InputStream inputStream) throws SQLException { throw new SQLFeatureNotSupportedException("setBlob not supported"); }
    @Override public void setNClob(int parameterIndex, Reader reader) throws SQLException { throw new SQLFeatureNotSupportedException("setNClob not supported"); }
}

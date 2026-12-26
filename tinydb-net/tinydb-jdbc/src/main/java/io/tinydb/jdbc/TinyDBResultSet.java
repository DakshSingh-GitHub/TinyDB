package io.tinydb.jdbc;

import io.tinydb.protocol.ProtocolMessage;
import io.tinydb.protocol.WireValue;

import java.io.InputStream;
import java.io.Reader;
import java.math.BigDecimal;
import java.net.URL;
import java.sql.Array;
import java.sql.Blob;
import java.sql.Clob;
import java.sql.Date;
import java.sql.NClob;
import java.sql.Ref;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.RowId;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.sql.SQLWarning;
import java.sql.SQLXML;
import java.sql.Statement;
import java.sql.Time;
import java.sql.Timestamp;
import java.time.Instant;
import java.time.LocalDate;
import java.util.Calendar;
import java.util.HexFormat;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Forward-only JDBC {@link ResultSet} over a materialized {@link ProtocolMessage.ResultSetResponse}.
 */
public final class TinyDBResultSet implements ResultSet {

    private final TinyDBStatement statement;
    private final TinyDBConnection connection;
    private final List<String> columns;
    private List<List<WireValue>> rows;
    private final Map<String, Integer> columnIndexByLowerName;
    private final TinyDBResultSetMetaData metaData;

    private final long streamCursorId;
    private boolean streamHasMore;
    private int fetchSize;
    private int cursor = -1;
    private int absoluteRow = 0;
    private boolean lastWasNull = false;
    private boolean closed = false;

    TinyDBResultSet(TinyDBStatement statement, ProtocolMessage.ResultSetResponse response) {
        this.statement = statement;
        this.connection = null;
        this.columns = response.columns();
        this.rows = response.rows();
        this.streamCursorId = 0L;
        this.streamHasMore = false;
        this.fetchSize = 0;
        this.columnIndexByLowerName = new HashMap<>(columns.size() * 2);
        for (int i = 0; i < columns.size(); i++) {
            // Preserve first matching column per JDBC specification.
            columnIndexByLowerName.putIfAbsent(columns.get(i).toLowerCase(Locale.ROOT), i + 1);
        }
        this.metaData = new TinyDBResultSetMetaData(columns, rows);
    }

    TinyDBResultSet(TinyDBStatement statement, TinyDBConnection connection,
                    ProtocolMessage.StreamOpenedResponse initial, int fetchSize) {
        this.statement = statement;
        this.connection = connection;
        this.columns = initial.columns();
        this.rows = initial.rows();
        this.streamCursorId = initial.cursorId();
        this.streamHasMore = initial.hasMore();
        this.fetchSize = fetchSize > 0 ? fetchSize : 1000;
        this.columnIndexByLowerName = new HashMap<>(columns.size() * 2);
        for (int i = 0; i < columns.size(); i++) {
            columnIndexByLowerName.putIfAbsent(columns.get(i).toLowerCase(Locale.ROOT), i + 1);
        }
        this.metaData = new TinyDBResultSetMetaData(columns, rows);
    }

    @Override
    public boolean next() throws SQLException {
        ensureOpen();
        if (cursor + 1 < rows.size()) {
            cursor++;
            absoluteRow++;
            return true;
        }
        while (streamHasMore && connection != null && streamCursorId > 0L) {
            ProtocolMessage.BatchDataResponse batch =
                    connection.fetchStreamBatch(streamCursorId, fetchSize, columns.size());
            this.rows = batch.rows();
            this.streamHasMore = batch.hasMore();
            if (!rows.isEmpty()) {
                cursor = 0;
                absoluteRow++;
                return true;
            }
        }
        cursor = rows.size();
        return false;
    }

    @Override
    public void close() {
        if (closed) {
            return;
        }
        closed = true;
        if (streamCursorId > 0L && streamHasMore && connection != null) {
            streamHasMore = false;
            connection.closeStream(streamCursorId);
        }
    }

    @Override
    public boolean isClosed() {
        return closed;
    }

    @Override
    public boolean wasNull() throws SQLException {
        ensureOpen();
        return lastWasNull;
    }

    @Override
    public int findColumn(String columnLabel) throws SQLException {
        ensureOpen();
        if (columnLabel == null) {
            throw new SQLException("Column label must not be null", "42703");
        }
        Integer idx = columnIndexByLowerName.get(columnLabel.toLowerCase(Locale.ROOT));
        if (idx == null) {
            throw new SQLException("Column not found: " + columnLabel, "42703");
        }
        return idx;
    }

    @Override
    public ResultSetMetaData getMetaData() throws SQLException {
        ensureOpen();
        return metaData;
    }

    @Override
    public Statement getStatement() throws SQLException {
        ensureOpen();
        return statement;
    }

    @Override
    public int getRow() throws SQLException {
        ensureOpen();
        if (cursor < 0 || cursor >= rows.size()) {
            return 0;
        }
        return absoluteRow;
    }

    @Override
    public boolean isBeforeFirst() throws SQLException {
        ensureOpen();
        return !rows.isEmpty() && cursor < 0;
    }

    @Override
    public boolean isAfterLast() throws SQLException {
        ensureOpen();
        return !rows.isEmpty() && cursor >= rows.size();
    }

    @Override
    public boolean isFirst() throws SQLException {
        ensureOpen();
        return !rows.isEmpty() && cursor == 0;
    }

    @Override
    public boolean isLast() throws SQLException {
        ensureOpen();
        return !rows.isEmpty() && cursor == rows.size() - 1;
    }

    @Override
    public String getString(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> null;
            case WireValue.StringValue sv -> sv.value();
            case WireValue.IntValue iv -> Long.toString(iv.value());
            case WireValue.DoubleValue dv -> Double.toString(dv.value());
            case WireValue.BoolValue bv -> Boolean.toString(bv.value());
            case WireValue.BlobValue bl -> "0x" + HexFormat.of().formatHex(bl.value());
            case WireValue.TimestampValue ts -> formatTimestamp(ts.microsSinceEpoch());
            case WireValue.DateValue dt -> LocalDate.ofEpochDay(dt.daysSinceEpoch()).toString();
            case WireValue.JsonValue jv -> jv.value();
            case WireValue.NumericValue nv -> nv.value();
            case WireValue.UuidValue uv -> uv.value();
        };
    }

    @Override
    public String getString(String columnLabel) throws SQLException {
        return getString(findColumn(columnLabel));
    }

    @Override
    public boolean getBoolean(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> false;
            case WireValue.BoolValue bv -> bv.value();
            case WireValue.IntValue iv -> iv.value() != 0L;
            case WireValue.DoubleValue dv -> dv.value() != 0.0;
            case WireValue.StringValue sv -> Boolean.parseBoolean(sv.value());
            case WireValue.JsonValue jv -> Boolean.parseBoolean(jv.value());
            case WireValue.NumericValue nv -> new BigDecimal(nv.value()).compareTo(BigDecimal.ZERO) != 0;
            case WireValue.UuidValue _ -> false;
            case WireValue.BlobValue bl -> bl.value().length > 0;
            case WireValue.TimestampValue ts -> ts.microsSinceEpoch() != 0L;
            case WireValue.DateValue dt -> dt.daysSinceEpoch() != 0;
        };
    }

    @Override
    public boolean getBoolean(String columnLabel) throws SQLException {
        return getBoolean(findColumn(columnLabel));
    }

    @Override
    public int getInt(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> 0;
            case WireValue.IntValue iv -> (int) iv.value();
            case WireValue.DoubleValue dv -> (int) dv.value();
            case WireValue.NumericValue nv -> new BigDecimal(nv.value()).intValue();
            case WireValue.BoolValue bv -> bv.value() ? 1 : 0;
            case WireValue.StringValue sv -> {
                try {
                    yield Integer.parseInt(sv.value().trim());
                } catch (NumberFormatException e) {
                    throw new SQLException("Cannot convert VARCHAR to int: " + sv.value(), "22018", e);
                }
            }
            case WireValue.DateValue dt -> dt.daysSinceEpoch();
            case WireValue.TimestampValue ts -> (int) ts.microsSinceEpoch();
            case WireValue.BlobValue _, WireValue.JsonValue _, WireValue.UuidValue _ ->
                    throw new SQLException("Cannot convert " + cell.type() + " to int", "22018");
        };
    }

    @Override
    public int getInt(String columnLabel) throws SQLException {
        return getInt(findColumn(columnLabel));
    }

    @Override
    public long getLong(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> 0L;
            case WireValue.IntValue iv -> iv.value();
            case WireValue.DoubleValue dv -> (long) dv.value();
            case WireValue.NumericValue nv -> new BigDecimal(nv.value()).longValue();
            case WireValue.BoolValue bv -> bv.value() ? 1L : 0L;
            case WireValue.StringValue sv -> {
                try {
                    yield Long.parseLong(sv.value().trim());
                } catch (NumberFormatException e) {
                    throw new SQLException("Cannot convert VARCHAR to long: " + sv.value(), "22018", e);
                }
            }
            case WireValue.DateValue dt -> (long) dt.daysSinceEpoch();
            case WireValue.TimestampValue ts -> ts.microsSinceEpoch();
            case WireValue.BlobValue _, WireValue.JsonValue _, WireValue.UuidValue _ ->
                    throw new SQLException("Cannot convert " + cell.type() + " to long", "22018");
        };
    }

    @Override
    public long getLong(String columnLabel) throws SQLException {
        return getLong(findColumn(columnLabel));
    }

    @Override
    public double getDouble(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> 0.0;
            case WireValue.DoubleValue dv -> dv.value();
            case WireValue.NumericValue nv -> new BigDecimal(nv.value()).doubleValue();
            case WireValue.IntValue iv -> (double) iv.value();
            case WireValue.BoolValue bv -> bv.value() ? 1.0 : 0.0;
            case WireValue.StringValue sv -> {
                try {
                    yield Double.parseDouble(sv.value().trim());
                } catch (NumberFormatException e) {
                    throw new SQLException("Cannot convert VARCHAR to double: " + sv.value(), "22018", e);
                }
            }
            case WireValue.DateValue dt -> (double) dt.daysSinceEpoch();
            case WireValue.TimestampValue ts -> (double) ts.microsSinceEpoch();
            case WireValue.BlobValue _, WireValue.JsonValue _, WireValue.UuidValue _ ->
                    throw new SQLException("Cannot convert " + cell.type() + " to double", "22018");
        };
    }

    @Override
    public double getDouble(String columnLabel) throws SQLException {
        return getDouble(findColumn(columnLabel));
    }

    @Override
    public Object getObject(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> null;
            case WireValue.IntValue iv -> iv.value();
            case WireValue.DoubleValue dv -> dv.value();
            case WireValue.StringValue sv -> sv.value();
            case WireValue.BoolValue bv -> bv.value();
            case WireValue.BlobValue bl -> bl.value();
            case WireValue.TimestampValue ts -> toSqlTimestamp(ts.microsSinceEpoch());
            case WireValue.DateValue dt -> Date.valueOf(LocalDate.ofEpochDay(dt.daysSinceEpoch()));
            case WireValue.JsonValue jv -> jv.value();
            case WireValue.NumericValue nv -> new BigDecimal(nv.value());
            case WireValue.UuidValue uv -> java.util.UUID.fromString(uv.value());
        };
    }

    private static Timestamp toSqlTimestamp(long microsSinceEpoch) {
        long secs = Math.floorDiv(microsSinceEpoch, 1_000_000L);
        int nanos = (int) Math.floorMod(microsSinceEpoch, 1_000_000L) * 1_000;
        return Timestamp.from(Instant.ofEpochSecond(secs, nanos));
    }

    private static String formatTimestamp(long microsSinceEpoch) {
        long secs = Math.floorDiv(microsSinceEpoch, 1_000_000L);
        int nanos = (int) Math.floorMod(microsSinceEpoch, 1_000_000L) * 1_000;
        return Instant.ofEpochSecond(secs, nanos).toString();
    }

    @Override
    public Object getObject(String columnLabel) throws SQLException {
        return getObject(findColumn(columnLabel));
    }

    @Override
    public int getType() throws SQLException {
        ensureOpen();
        return TYPE_FORWARD_ONLY;
    }

    @Override
    public int getConcurrency() throws SQLException {
        ensureOpen();
        return CONCUR_READ_ONLY;
    }

    @Override
    public int getFetchDirection() throws SQLException {
        ensureOpen();
        return FETCH_FORWARD;
    }

    @Override
    public void setFetchDirection(int direction) throws SQLException {
        ensureOpen();
        if (direction != FETCH_FORWARD) {
            throw new SQLFeatureNotSupportedException("Only FETCH_FORWARD is supported");
        }
    }

    @Override
    public int getFetchSize() throws SQLException {
        ensureOpen();
        return fetchSize;
    }

    @Override
    public void setFetchSize(int rows) throws SQLException {
        ensureOpen();
        if (rows < 0) {
            throw new SQLException("Fetch size must be >= 0", "22023");
        }
        this.fetchSize = rows;
    }

    @Override
    public int getHoldability() throws SQLException {
        ensureOpen();
        return CLOSE_CURSORS_AT_COMMIT;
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

    private WireValue readCell(int columnIndex) throws SQLException {
        ensureOpen();
        if (cursor < 0 || cursor >= rows.size()) {
            throw new SQLException("ResultSet cursor is not positioned on a valid row", "24000");
        }
        if (columnIndex < 1 || columnIndex > columns.size()) {
            throw new SQLException(
                    "Column index out of range: " + columnIndex + " (1.." + columns.size() + ")", "07009");
        }
        WireValue cell = rows.get(cursor).get(columnIndex - 1);
        lastWasNull = (cell instanceof WireValue.NullValue);
        return cell;
    }

    private void ensureOpen() throws SQLException {
        if (closed) {
            throw new SQLException("ResultSet is closed", "08003");
        }
    }

    // --- Unsupported optional JDBC ResultSet methods ---

    @Override
    public byte getByte(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getByte is not supported");
    }

    @Override
    public short getShort(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getShort is not supported");
    }

    @Override
    public float getFloat(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getFloat is not supported");
    }

    @Override
    @Deprecated
    public BigDecimal getBigDecimal(int columnIndex, int scale) throws SQLException {
        throw new SQLFeatureNotSupportedException("getBigDecimal is not supported");
    }

    @Override
    public byte[] getBytes(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> null;
            case WireValue.BlobValue bl -> bl.value();
            case WireValue.StringValue sv -> sv.value().getBytes(java.nio.charset.StandardCharsets.UTF_8);
            case WireValue.JsonValue jv -> jv.value().getBytes(java.nio.charset.StandardCharsets.UTF_8);
            default -> throw new SQLException("Cannot convert " + cell.type() + " to byte[]", "22018");
        };
    }

    @Override
    public Date getDate(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> null;
            case WireValue.DateValue dt -> Date.valueOf(LocalDate.ofEpochDay(dt.daysSinceEpoch()));
            case WireValue.TimestampValue ts -> Date.valueOf(LocalDate.ofEpochDay(
                    Math.floorDiv(ts.microsSinceEpoch(), 86_400_000_000L)));
            case WireValue.StringValue sv -> Date.valueOf(LocalDate.parse(sv.value().trim()));
            default -> throw new SQLException("Cannot convert " + cell.type() + " to Date", "22018");
        };
    }

    @Override
    public Time getTime(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getTime is not supported");
    }

    @Override
    public Timestamp getTimestamp(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> null;
            case WireValue.TimestampValue ts -> toSqlTimestamp(ts.microsSinceEpoch());
            case WireValue.DateValue dt -> toSqlTimestamp((long) dt.daysSinceEpoch() * 86_400_000_000L);
            case WireValue.StringValue sv -> Timestamp.valueOf(sv.value().trim().replace('T', ' ').replace("Z", ""));
            default -> throw new SQLException("Cannot convert " + cell.type() + " to Timestamp", "22018");
        };
    }

    @Override
    public InputStream getAsciiStream(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getAsciiStream is not supported");
    }

    @Override
    @Deprecated
    public InputStream getUnicodeStream(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getUnicodeStream is not supported");
    }

    @Override
    public InputStream getBinaryStream(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getBinaryStream is not supported");
    }

    @Override
    public byte getByte(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getByte is not supported");
    }

    @Override
    public short getShort(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getShort is not supported");
    }

    @Override
    public float getFloat(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getFloat is not supported");
    }

    @Override
    @Deprecated
    public BigDecimal getBigDecimal(String columnLabel, int scale) throws SQLException {
        throw new SQLFeatureNotSupportedException("getBigDecimal is not supported");
    }

    @Override
    public byte[] getBytes(String columnLabel) throws SQLException {
        return getBytes(findColumn(columnLabel));
    }

    @Override
    public Date getDate(String columnLabel) throws SQLException {
        return getDate(findColumn(columnLabel));
    }

    @Override
    public Time getTime(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getTime is not supported");
    }

    @Override
    public Timestamp getTimestamp(String columnLabel) throws SQLException {
        return getTimestamp(findColumn(columnLabel));
    }

    @Override
    public InputStream getAsciiStream(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getAsciiStream is not supported");
    }

    @Override
    @Deprecated
    public InputStream getUnicodeStream(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getUnicodeStream is not supported");
    }

    @Override
    public InputStream getBinaryStream(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getBinaryStream is not supported");
    }

    @Override
    public String getCursorName() throws SQLException {
        throw new SQLFeatureNotSupportedException("getCursorName is not supported");
    }

    @Override
    public Reader getCharacterStream(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getCharacterStream is not supported");
    }

    @Override
    public Reader getCharacterStream(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getCharacterStream is not supported");
    }

    @Override
    public BigDecimal getBigDecimal(int columnIndex) throws SQLException {
        WireValue cell = readCell(columnIndex);
        return switch (cell) {
            case WireValue.NullValue _ -> null;
            case WireValue.NumericValue nv -> new BigDecimal(nv.value());
            case WireValue.IntValue iv -> BigDecimal.valueOf(iv.value());
            case WireValue.DoubleValue dv -> BigDecimal.valueOf(dv.value());
            case WireValue.StringValue sv -> new BigDecimal(sv.value().trim());
            default -> throw new SQLException("Cannot convert " + cell.type() + " to BigDecimal", "22018");
        };
    }

    @Override
    public BigDecimal getBigDecimal(String columnLabel) throws SQLException {
        return getBigDecimal(findColumn(columnLabel));
    }

    @Override
    public void beforeFirst() throws SQLException {
        throw new SQLFeatureNotSupportedException("Forward-only ResultSet");
    }

    @Override
    public void afterLast() throws SQLException {
        throw new SQLFeatureNotSupportedException("Forward-only ResultSet");
    }

    @Override
    public boolean first() throws SQLException {
        throw new SQLFeatureNotSupportedException("Forward-only ResultSet");
    }

    @Override
    public boolean last() throws SQLException {
        throw new SQLFeatureNotSupportedException("Forward-only ResultSet");
    }

    @Override
    public boolean absolute(int row) throws SQLException {
        throw new SQLFeatureNotSupportedException("Forward-only ResultSet");
    }

    @Override
    public boolean relative(int rows) throws SQLException {
        throw new SQLFeatureNotSupportedException("Forward-only ResultSet");
    }

    @Override
    public boolean previous() throws SQLException {
        throw new SQLFeatureNotSupportedException("Forward-only ResultSet");
    }

    @Override
    public boolean rowUpdated() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public boolean rowInserted() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public boolean rowDeleted() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNull(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBoolean(int columnIndex, boolean x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateByte(int columnIndex, byte x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateShort(int columnIndex, short x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateInt(int columnIndex, int x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateLong(int columnIndex, long x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateFloat(int columnIndex, float x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateDouble(int columnIndex, double x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBigDecimal(int columnIndex, BigDecimal x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateString(int columnIndex, String x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBytes(int columnIndex, byte[] x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateDate(int columnIndex, Date x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateTime(int columnIndex, Time x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateTimestamp(int columnIndex, Timestamp x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateAsciiStream(int columnIndex, InputStream x, int length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBinaryStream(int columnIndex, InputStream x, int length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateCharacterStream(int columnIndex, Reader x, int length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateObject(int columnIndex, Object x, int scaleOrLength) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateObject(int columnIndex, Object x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNull(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBoolean(String columnLabel, boolean x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateByte(String columnLabel, byte x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateShort(String columnLabel, short x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateInt(String columnLabel, int x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateLong(String columnLabel, long x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateFloat(String columnLabel, float x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateDouble(String columnLabel, double x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBigDecimal(String columnLabel, BigDecimal x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateString(String columnLabel, String x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBytes(String columnLabel, byte[] x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateDate(String columnLabel, Date x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateTime(String columnLabel, Time x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateTimestamp(String columnLabel, Timestamp x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateAsciiStream(String columnLabel, InputStream x, int length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBinaryStream(String columnLabel, InputStream x, int length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateCharacterStream(String columnLabel, Reader reader, int length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateObject(String columnLabel, Object x, int scaleOrLength) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateObject(String columnLabel, Object x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void insertRow() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateRow() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void deleteRow() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void refreshRow() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void cancelRowUpdates() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void moveToInsertRow() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void moveToCurrentRow() throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public Object getObject(int columnIndex, Map<String, Class<?>> map) throws SQLException {
        throw new SQLFeatureNotSupportedException("getObject with type map is not supported");
    }

    @Override
    public Ref getRef(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getRef is not supported");
    }

    @Override
    public Blob getBlob(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getBlob is not supported");
    }

    @Override
    public Clob getClob(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getClob is not supported");
    }

    @Override
    public Array getArray(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getArray is not supported");
    }

    @Override
    public Object getObject(String columnLabel, Map<String, Class<?>> map) throws SQLException {
        throw new SQLFeatureNotSupportedException("getObject with type map is not supported");
    }

    @Override
    public Ref getRef(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getRef is not supported");
    }

    @Override
    public Blob getBlob(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getBlob is not supported");
    }

    @Override
    public Clob getClob(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getClob is not supported");
    }

    @Override
    public Array getArray(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getArray is not supported");
    }

    @Override
    public Date getDate(int columnIndex, Calendar cal) throws SQLException {
        throw new SQLFeatureNotSupportedException("getDate is not supported");
    }

    @Override
    public Date getDate(String columnLabel, Calendar cal) throws SQLException {
        throw new SQLFeatureNotSupportedException("getDate is not supported");
    }

    @Override
    public Time getTime(int columnIndex, Calendar cal) throws SQLException {
        throw new SQLFeatureNotSupportedException("getTime is not supported");
    }

    @Override
    public Time getTime(String columnLabel, Calendar cal) throws SQLException {
        throw new SQLFeatureNotSupportedException("getTime is not supported");
    }

    @Override
    public Timestamp getTimestamp(int columnIndex, Calendar cal) throws SQLException {
        throw new SQLFeatureNotSupportedException("getTimestamp is not supported");
    }

    @Override
    public Timestamp getTimestamp(String columnLabel, Calendar cal) throws SQLException {
        throw new SQLFeatureNotSupportedException("getTimestamp is not supported");
    }

    @Override
    public URL getURL(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getURL is not supported");
    }

    @Override
    public URL getURL(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getURL is not supported");
    }

    @Override
    public void updateRef(int columnIndex, Ref x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateRef(String columnLabel, Ref x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBlob(int columnIndex, Blob x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBlob(String columnLabel, Blob x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateClob(int columnIndex, Clob x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateClob(String columnLabel, Clob x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateArray(int columnIndex, Array x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateArray(String columnLabel, Array x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public RowId getRowId(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getRowId is not supported");
    }

    @Override
    public RowId getRowId(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getRowId is not supported");
    }

    @Override
    public void updateRowId(int columnIndex, RowId x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateRowId(String columnLabel, RowId x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNString(int columnIndex, String nString) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNString(String columnLabel, String nString) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNClob(int columnIndex, NClob nClob) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNClob(String columnLabel, NClob nClob) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public NClob getNClob(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getNClob is not supported");
    }

    @Override
    public NClob getNClob(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getNClob is not supported");
    }

    @Override
    public SQLXML getSQLXML(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getSQLXML is not supported");
    }

    @Override
    public SQLXML getSQLXML(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getSQLXML is not supported");
    }

    @Override
    public void updateSQLXML(int columnIndex, SQLXML xmlObject) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateSQLXML(String columnLabel, SQLXML xmlObject) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public String getNString(int columnIndex) throws SQLException {
        return getString(columnIndex);
    }

    @Override
    public String getNString(String columnLabel) throws SQLException {
        return getString(columnLabel);
    }

    @Override
    public Reader getNCharacterStream(int columnIndex) throws SQLException {
        throw new SQLFeatureNotSupportedException("getNCharacterStream is not supported");
    }

    @Override
    public Reader getNCharacterStream(String columnLabel) throws SQLException {
        throw new SQLFeatureNotSupportedException("getNCharacterStream is not supported");
    }

    @Override
    public void updateNCharacterStream(int columnIndex, Reader x, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNCharacterStream(String columnLabel, Reader reader, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateAsciiStream(int columnIndex, InputStream x, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBinaryStream(int columnIndex, InputStream x, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateCharacterStream(int columnIndex, Reader x, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateAsciiStream(String columnLabel, InputStream x, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBinaryStream(String columnLabel, InputStream x, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateCharacterStream(String columnLabel, Reader reader, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBlob(int columnIndex, InputStream inputStream, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBlob(String columnLabel, InputStream inputStream, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateClob(int columnIndex, Reader reader, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateClob(String columnLabel, Reader reader, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNClob(int columnIndex, Reader reader, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNClob(String columnLabel, Reader reader, long length) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNCharacterStream(int columnIndex, Reader x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNCharacterStream(String columnLabel, Reader reader) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateAsciiStream(int columnIndex, InputStream x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBinaryStream(int columnIndex, InputStream x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateCharacterStream(int columnIndex, Reader x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateAsciiStream(String columnLabel, InputStream x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBinaryStream(String columnLabel, InputStream x) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateCharacterStream(String columnLabel, Reader reader) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBlob(int columnIndex, InputStream inputStream) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateBlob(String columnLabel, InputStream inputStream) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateClob(int columnIndex, Reader reader) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateClob(String columnLabel, Reader reader) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNClob(int columnIndex, Reader reader) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public void updateNClob(String columnLabel, Reader reader) throws SQLException {
        throw new SQLFeatureNotSupportedException("Read-only ResultSet");
    }

    @Override
    public <T> T getObject(int columnIndex, Class<T> type) throws SQLException {
        throw new SQLFeatureNotSupportedException("getObject(int, Class) is not supported");
    }

    @Override
    public <T> T getObject(String columnLabel, Class<T> type) throws SQLException {
        throw new SQLFeatureNotSupportedException("getObject(String, Class) is not supported");
    }
}

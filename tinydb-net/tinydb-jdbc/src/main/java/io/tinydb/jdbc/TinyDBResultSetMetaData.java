package io.tinydb.jdbc;

import io.tinydb.protocol.DataType;
import io.tinydb.protocol.WireValue;

import java.sql.ResultSetMetaData;
import java.sql.SQLException;
import java.sql.Types;
import java.util.List;

/**
 * JDBC {@link ResultSetMetaData} describing column names and inferred SQL types.
 */
public final class TinyDBResultSetMetaData implements ResultSetMetaData {

    private final List<String> columns;
    private final DataType[] columnTypes;

    TinyDBResultSetMetaData(List<String> columns, List<List<WireValue>> rows) {
        this.columns = List.copyOf(columns);
        this.columnTypes = new DataType[this.columns.size()];
        for (int c = 0; c < this.columns.size(); c++) {
            DataType inferred = DataType.NULL;
            for (List<WireValue> row : rows) {
                WireValue val = row.get(c);
                if (val.type() != DataType.NULL) {
                    inferred = val.type();
                    break;
                }
            }
            this.columnTypes[c] = inferred;
        }
    }

    @Override
    public int getColumnCount() {
        return columns.size();
    }

    @Override
    public String getColumnName(int column) throws SQLException {
        return columns.get(checkColumnIndex(column));
    }

    @Override
    public String getColumnLabel(int column) throws SQLException {
        return columns.get(checkColumnIndex(column));
    }

    @Override
    public int getColumnType(int column) throws SQLException {
        return switch (columnTypes[checkColumnIndex(column)]) {
            case INT64 -> Types.BIGINT;
            case DOUBLE -> Types.DOUBLE;
            case VARCHAR -> Types.VARCHAR;
            case BOOL -> Types.BOOLEAN;
            case BLOB -> Types.VARBINARY;
            case TIMESTAMP -> Types.TIMESTAMP;
            case DATE -> Types.DATE;
            case JSON -> Types.VARCHAR;
            case NUMERIC -> Types.NUMERIC;
            case UUID -> Types.OTHER;
            case NULL -> Types.NULL;
        };
    }

    @Override
    public String getColumnTypeName(int column) throws SQLException {
        return switch (columnTypes[checkColumnIndex(column)]) {
            case INT64 -> "INT64";
            case DOUBLE -> "DOUBLE";
            case VARCHAR -> "VARCHAR";
            case BOOL -> "BOOL";
            case BLOB -> "BLOB";
            case TIMESTAMP -> "TIMESTAMP";
            case DATE -> "DATE";
            case JSON -> "JSON";
            case NUMERIC -> "NUMERIC";
            case UUID -> "UUID";
            case NULL -> "NULL";
        };
    }

    @Override
    public String getColumnClassName(int column) throws SQLException {
        return switch (columnTypes[checkColumnIndex(column)]) {
            case INT64 -> Long.class.getName();
            case DOUBLE -> Double.class.getName();
            case VARCHAR, JSON -> String.class.getName();
            case NUMERIC -> java.math.BigDecimal.class.getName();
            case UUID -> java.util.UUID.class.getName();
            case BOOL -> Boolean.class.getName();
            case BLOB -> byte[].class.getName();
            case TIMESTAMP -> java.sql.Timestamp.class.getName();
            case DATE -> java.sql.Date.class.getName();
            case NULL -> Object.class.getName();
        };
    }

    @Override
    public int isNullable(int column) throws SQLException {
        checkColumnIndex(column);
        return columnNullable;
    }

    @Override
    public boolean isSigned(int column) throws SQLException {
        DataType type = columnTypes[checkColumnIndex(column)];
        return type == DataType.INT64 || type == DataType.DOUBLE || type == DataType.NUMERIC;
    }

    @Override
    public boolean isAutoIncrement(int column) throws SQLException {
        checkColumnIndex(column);
        return false;
    }

    @Override
    public boolean isCaseSensitive(int column) throws SQLException {
        checkColumnIndex(column);
        return true;
    }

    @Override
    public boolean isSearchable(int column) throws SQLException {
        checkColumnIndex(column);
        return true;
    }

    @Override
    public boolean isCurrency(int column) throws SQLException {
        checkColumnIndex(column);
        return false;
    }

    @Override
    public int getColumnDisplaySize(int column) throws SQLException {
        return switch (columnTypes[checkColumnIndex(column)]) {
            case INT64 -> 20;
            case DOUBLE -> 24;
            case BOOL -> 5;
            case VARCHAR, JSON, BLOB -> 255;
            case NUMERIC -> 40;
            case UUID -> 36;
            case TIMESTAMP -> 26;
            case DATE -> 10;
            case NULL -> 4;
        };
    }

    @Override
    public String getSchemaName(int column) throws SQLException {
        checkColumnIndex(column);
        return "";
    }

    @Override
    public int getPrecision(int column) throws SQLException {
        return switch (columnTypes[checkColumnIndex(column)]) {
            case INT64 -> 19;
            case DOUBLE -> 17;
            case BOOL -> 1;
            case TIMESTAMP -> 26;
            case DATE -> 10;
            case VARCHAR, BLOB, JSON, NULL -> 0;
            case NUMERIC -> 38;
            case UUID -> 36;
        };
    }

    @Override
    public int getScale(int column) throws SQLException {
        checkColumnIndex(column);
        return 0;
    }

    @Override
    public String getTableName(int column) throws SQLException {
        checkColumnIndex(column);
        return "";
    }

    @Override
    public String getCatalogName(int column) throws SQLException {
        checkColumnIndex(column);
        return "";
    }

    @Override
    public boolean isReadOnly(int column) throws SQLException {
        checkColumnIndex(column);
        return true;
    }

    @Override
    public boolean isWritable(int column) throws SQLException {
        checkColumnIndex(column);
        return false;
    }

    @Override
    public boolean isDefinitelyWritable(int column) throws SQLException {
        checkColumnIndex(column);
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

    private int checkColumnIndex(int column) throws SQLException {
        if (column < 1 || column > columns.size()) {
            throw new SQLException(
                    "Column index out of range: " + column + " (1.." + columns.size() + ")", "07009");
        }
        return column - 1;
    }
}

package io.tinydb.jdbc;

import io.tinydb.protocol.DataType;
import io.tinydb.protocol.ProtocolMessage;
import io.tinydb.protocol.WireValue;

import java.sql.Connection;
import java.sql.DatabaseMetaData;
import java.sql.ResultSet;
import java.sql.RowIdLifetime;
import java.sql.SQLException;
import java.sql.Types;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.regex.Pattern;

/**
 * JDBC {@link DatabaseMetaData} implementation backed by TinyDB {@code SCHEMA_INFO} requests.
 */
public final class TinyDBDatabaseMetaData implements DatabaseMetaData {

    private static final String DEFAULT_CATALOG = "default";
    private static final String DEFAULT_SCHEMA = "public";

    private final TinyDBConnection connection;

    TinyDBDatabaseMetaData(TinyDBConnection connection) {
        this.connection = connection;
    }

    private static TinyDBResultSet emptyOrRows(List<String> columns, List<List<WireValue>> rows) {
        return new TinyDBResultSet(
                null,
                new ProtocolMessage.ResultSetResponse(columns, rows, false, 0.0));
    }

    private static WireValue str(String v) {
        return v == null ? WireValue.NullValue.INSTANCE : new WireValue.StringValue(v);
    }

    private static WireValue i64(long v) {
        return new WireValue.IntValue(v);
    }

    private static WireValue bool(boolean v) {
        return new WireValue.BoolValue(v);
    }

    private static boolean matchesLike(String value, String pattern) {
        if (pattern == null || pattern.isEmpty() || "%".equals(pattern)) {
            return true;
        }
        StringBuilder regex = new StringBuilder("^");
        for (int i = 0; i < pattern.length(); i++) {
            char c = pattern.charAt(i);
            if (c == '%') {
                regex.append(".*");
            } else if (c == '_') {
                regex.append('.');
            } else {
                regex.append(Pattern.quote(String.valueOf(c)));
            }
        }
        regex.append('$');
        return Pattern.compile(regex.toString(), Pattern.CASE_INSENSITIVE).matcher(value).matches();
    }

    private static int toJdbcType(DataType type) {
        return switch (type) {
            case INT64 -> Types.BIGINT;
            case DOUBLE -> Types.DOUBLE;
            case VARCHAR, JSON -> Types.VARCHAR;
            case NUMERIC -> Types.NUMERIC;
            case UUID -> Types.OTHER;
            case BOOL -> Types.BOOLEAN;
            case BLOB -> Types.VARBINARY;
            case TIMESTAMP -> Types.TIMESTAMP;
            case DATE -> Types.DATE;
            case NULL -> Types.NULL;
        };
    }

    private static int defaultColumnSize(DataType type) {
        return switch (type) {
            case INT64 -> 19;
            case DOUBLE -> 15;
            case BOOL -> 1;
            case DATE -> 10;
            case TIMESTAMP -> 26;
            case VARCHAR, JSON, BLOB -> 65535;
            case NUMERIC -> 38;
            case UUID -> 36;
            case NULL -> 0;
        };
    }

    // --- Catalog / Schema / Table introspection ---

    @Override
    public ResultSet getCatalogs() {
        return emptyOrRows(
                List.of("TABLE_CAT"),
                List.of(List.of(str(DEFAULT_CATALOG))));
    }

    @Override
    public ResultSet getSchemas() {
        return emptyOrRows(
                List.of("TABLE_SCHEM", "TABLE_CATALOG"),
                List.of(List.of(str(DEFAULT_SCHEMA), str(DEFAULT_CATALOG))));
    }

    @Override
    public ResultSet getSchemas(String catalog, String schemaPattern) {
        if (!matchesLike(DEFAULT_SCHEMA, schemaPattern)) {
            return emptyOrRows(List.of("TABLE_SCHEM", "TABLE_CATALOG"), List.of());
        }
        return getSchemas();
    }

    @Override
    public ResultSet getTableTypes() {
        return emptyOrRows(
                List.of("TABLE_TYPE"),
                List.of(List.of(str("TABLE")), List.of(str("VIEW"))));
    }

    @Override
    public ResultSet getTables(String catalog, String schemaPattern, String tableNamePattern, String[] types)
            throws SQLException {
        List<String> cols = List.of(
                "TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME", "TABLE_TYPE", "REMARKS",
                "TYPE_CAT", "TYPE_SCHEM", "TYPE_NAME", "SELF_REFERENCING_COL_NAME", "REF_GENERATION");

        boolean wantsTable = true;
        boolean wantsView = true;
        if (types != null && types.length > 0) {
            wantsTable = Arrays.stream(types)
                    .anyMatch(t -> t != null && "TABLE".equalsIgnoreCase(t));
            wantsView = Arrays.stream(types)
                    .anyMatch(t -> t != null && "VIEW".equalsIgnoreCase(t));
            if (!wantsTable && !wantsView) {
                return emptyOrRows(cols, List.of());
            }
        }
        if (!matchesLike(DEFAULT_SCHEMA, schemaPattern)) {
            return emptyOrRows(cols, List.of());
        }

        ProtocolMessage.SchemaInfoResponse schema = connection.fetchSchemaInfo();
        List<List<WireValue>> rows = new ArrayList<>();
        if (wantsTable) {
            for (ProtocolMessage.TableSchema tbl : schema.tables()) {
                if (!matchesLike(tbl.name(), tableNamePattern)) {
                    continue;
                }
                rows.add(List.of(
                        str(DEFAULT_CATALOG), str(DEFAULT_SCHEMA), str(tbl.name()), str("TABLE"), str(""),
                        WireValue.NullValue.INSTANCE, WireValue.NullValue.INSTANCE, WireValue.NullValue.INSTANCE,
                        WireValue.NullValue.INSTANCE, WireValue.NullValue.INSTANCE));
            }
        }
        if (wantsView) {
            for (ProtocolMessage.ViewSchema view : schema.views()) {
                if (!matchesLike(view.name(), tableNamePattern)) {
                    continue;
                }
                rows.add(List.of(
                        str(DEFAULT_CATALOG), str(DEFAULT_SCHEMA), str(view.name()), str("VIEW"), str(""),
                        WireValue.NullValue.INSTANCE, WireValue.NullValue.INSTANCE, WireValue.NullValue.INSTANCE,
                        WireValue.NullValue.INSTANCE, WireValue.NullValue.INSTANCE));
            }
        }
        return emptyOrRows(cols, rows);
    }

    @Override
    public ResultSet getColumns(String catalog, String schemaPattern, String tableNamePattern, String columnNamePattern)
            throws SQLException {
        List<String> cols = List.of(
                "TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME", "COLUMN_NAME", "DATA_TYPE",
                "TYPE_NAME", "COLUMN_SIZE", "BUFFER_LENGTH", "DECIMAL_DIGITS", "NUM_PREC_RADIX",
                "NULLABLE", "REMARKS", "COLUMN_DEF", "SQL_DATA_TYPE", "SQL_DATETIME_SUB",
                "CHAR_OCTET_LENGTH", "ORDINAL_POSITION", "IS_NULLABLE", "SCOPE_CATALOG",
                "SCOPE_SCHEMA", "SCOPE_TABLE", "SOURCE_DATA_TYPE", "IS_AUTOINCREMENT", "IS_GENERATEDCOLUMN");

        if (!matchesLike(DEFAULT_SCHEMA, schemaPattern)) {
            return emptyOrRows(cols, List.of());
        }

        ProtocolMessage.SchemaInfoResponse schema = connection.fetchSchemaInfo();
        List<List<WireValue>> rows = new ArrayList<>();
        for (ProtocolMessage.TableSchema tbl : schema.tables()) {
            if (!matchesLike(tbl.name(), tableNamePattern)) {
                continue;
            }
            int ordinal = 1;
            for (ProtocolMessage.ColumnSchema col : tbl.columns()) {
                if (matchesLike(col.name(), columnNamePattern)) {
                    int size = defaultColumnSize(col.type());
                    int nullableCode = col.nullable() ? columnNullable : columnNoNulls;
                    rows.add(List.of(
                            str(DEFAULT_CATALOG), str(DEFAULT_SCHEMA), str(tbl.name()), str(col.name()),
                            i64(toJdbcType(col.type())), str(col.type().name()), i64(size),
                            WireValue.NullValue.INSTANCE,
                            i64(col.type() == DataType.DOUBLE ? 15 : 0),
                            i64(10),
                            i64(nullableCode), str(""), WireValue.NullValue.INSTANCE,
                            i64(0), i64(0), i64(size), i64(ordinal),
                            str(col.nullable() ? "YES" : "NO"),
                            WireValue.NullValue.INSTANCE, WireValue.NullValue.INSTANCE,
                            WireValue.NullValue.INSTANCE, WireValue.NullValue.INSTANCE,
                            str("NO"), str("NO")));
                }
                ordinal++;
            }
        }
        return emptyOrRows(cols, rows);
    }

    @Override
    public ResultSet getPrimaryKeys(String catalog, String schema, String table) throws SQLException {
        List<String> cols = List.of("TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME", "COLUMN_NAME", "KEY_SEQ", "PK_NAME");
        ProtocolMessage.SchemaInfoResponse info = connection.fetchSchemaInfo();
        List<List<WireValue>> rows = new ArrayList<>();
        for (ProtocolMessage.TableSchema tbl : info.tables()) {
            if (table != null && !tbl.name().equalsIgnoreCase(table)) {
                continue;
            }
            int seq = 1;
            for (ProtocolMessage.ColumnSchema col : tbl.columns()) {
                if (col.primaryKey()) {
                    rows.add(List.of(
                            str(DEFAULT_CATALOG), str(DEFAULT_SCHEMA), str(tbl.name()),
                            str(col.name()), i64(seq++), str("__pk_" + tbl.name())));
                }
            }
        }
        return emptyOrRows(cols, rows);
    }

    @Override
    public ResultSet getIndexInfo(String catalog, String schema, String table, boolean unique, boolean approximate)
            throws SQLException {
        List<String> cols = List.of(
                "TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME", "NON_UNIQUE", "INDEX_QUALIFIER",
                "INDEX_NAME", "TYPE", "ORDINAL_POSITION", "COLUMN_NAME", "ASC_OR_DESC",
                "CARDINALITY", "PAGES", "FILTER_CONDITION");
        ProtocolMessage.SchemaInfoResponse info = connection.fetchSchemaInfo();
        List<List<WireValue>> rows = new ArrayList<>();
        for (ProtocolMessage.IndexSchema idx : info.indexes()) {
            if (table != null && !idx.tableName().equalsIgnoreCase(table)) {
                continue;
            }
            if (unique && !idx.unique()) {
                continue;
            }
            rows.add(List.of(
                    str(DEFAULT_CATALOG), str(DEFAULT_SCHEMA), str(idx.tableName()),
                    bool(!idx.unique()), str(DEFAULT_CATALOG), str(idx.name()),
                    i64(tableIndexOther), i64(1), str(idx.columnName()), str("A"),
                    i64(0), i64(0), WireValue.NullValue.INSTANCE));
        }
        return emptyOrRows(cols, rows);
    }

    @Override
    public ResultSet getTypeInfo() {
        List<String> cols = List.of(
                "TYPE_NAME", "DATA_TYPE", "PRECISION", "LITERAL_PREFIX", "LITERAL_SUFFIX",
                "CREATE_PARAMS", "NULLABLE", "CASE_SENSITIVE", "SEARCHABLE", "UNSIGNED_ATTRIBUTE",
                "FIXED_PREC_SCALE", "AUTO_INCREMENT", "LOCAL_TYPE_NAME", "MINIMUM_SCALE",
                "MAXIMUM_SCALE", "SQL_DATA_TYPE", "SQL_DATETIME_SUB", "NUM_PREC_RADIX");
        List<List<WireValue>> rows = new ArrayList<>();
        for (DataType dt : List.of(
                DataType.INT64, DataType.DOUBLE, DataType.VARCHAR, DataType.BOOL,
                DataType.BLOB, DataType.TIMESTAMP, DataType.DATE, DataType.JSON,
                DataType.NUMERIC, DataType.UUID)) {
            boolean quoted = dt == DataType.VARCHAR || dt == DataType.TIMESTAMP
                    || dt == DataType.DATE || dt == DataType.JSON || dt == DataType.UUID;
            rows.add(List.of(
                    str(dt.name()), i64(toJdbcType(dt)), i64(defaultColumnSize(dt)),
                    quoted ? str("'") : WireValue.NullValue.INSTANCE,
                    quoted ? str("'") : WireValue.NullValue.INSTANCE,
                    WireValue.NullValue.INSTANCE, i64(typeNullable), bool(true),
                    i64(typeSearchable), bool(false), bool(false), bool(false),
                    str(dt.name()), i64(0), i64(dt == DataType.DOUBLE ? 15 : 0),
                    i64(0), i64(0), i64(10)));
        }
        return emptyOrRows(cols, rows);
    }

    // --- Identity & capabilities ---

    @Override public String getDatabaseProductName() { return "TinyDB"; }
    @Override public String getDatabaseProductVersion() { return "0.1.0"; }
    @Override public int getDatabaseMajorVersion() { return 0; }
    @Override public int getDatabaseMinorVersion() { return 1; }
    @Override public String getDriverName() { return "TinyDB JDBC Driver"; }
    @Override public String getDriverVersion() { return "0.1.0"; }
    @Override public int getDriverMajorVersion() { return TinyDBDriver.MAJOR_VERSION; }
    @Override public int getDriverMinorVersion() { return TinyDBDriver.MINOR_VERSION; }
    @Override public int getJDBCMajorVersion() { return 4; }
    @Override public int getJDBCMinorVersion() { return 3; }
    @Override public String getURL() { return connection.jdbcUrl(); }
    @Override public String getUserName() { return connection.username(); }
    @Override public Connection getConnection() { return connection; }
    @Override public String getIdentifierQuoteString() { return "\""; }
    @Override public String getCatalogTerm() { return "database"; }
    @Override public String getSchemaTerm() { return "schema"; }
    @Override public String getProcedureTerm() { return "procedure"; }
    @Override public String getCatalogSeparator() { return "."; }
    @Override public String getSearchStringEscape() { return "\\"; }
    @Override public String getExtraNameCharacters() { return ""; }
    @Override public String getSQLKeywords() { return "ANALYZE,VACUUM,SAVEPOINT,RETURNING,CONFLICT,ILIKE,JSON"; }
    @Override public String getNumericFunctions() { return "ABS,ROUND,FLOOR,CEIL,POWER,SQRT,MOD"; }
    @Override public String getStringFunctions() { return "LOWER,UPPER,LENGTH,SUBSTR,TRIM,REPLACE,CONCAT,LEFT,RIGHT,INSTR"; }
    @Override public String getSystemFunctions() { return "COALESCE,IFNULL,NULLIF,JSON_EXTRACT"; }
    @Override public String getTimeDateFunctions() { return "NOW,CURRENT_DATE"; }

    @Override public boolean supportsTransactions() { return true; }
    @Override public boolean supportsSavepoints() { return true; }
    @Override public boolean supportsDataDefinitionAndDataManipulationTransactions() { return true; }
    @Override public boolean supportsDataManipulationTransactionsOnly() { return false; }
    @Override public boolean supportsTransactionIsolationLevel(int level) {
        return level == Connection.TRANSACTION_READ_COMMITTED
                || level == Connection.TRANSACTION_REPEATABLE_READ
                || level == Connection.TRANSACTION_SERIALIZABLE;
    }
    @Override public int getDefaultTransactionIsolation() { return Connection.TRANSACTION_READ_COMMITTED; }
    @Override public boolean supportsBatchUpdates() { return true; }
    @Override public boolean supportsGetGeneratedKeys() { return true; }
    @Override public boolean supportsResultSetType(int type) { return type == ResultSet.TYPE_FORWARD_ONLY; }
    @Override public boolean supportsResultSetConcurrency(int type, int concurrency) {
        return type == ResultSet.TYPE_FORWARD_ONLY && concurrency == ResultSet.CONCUR_READ_ONLY;
    }
    @Override public boolean supportsResultSetHoldability(int holdability) { return holdability == ResultSet.CLOSE_CURSORS_AT_COMMIT; }
    @Override public int getResultSetHoldability() { return ResultSet.CLOSE_CURSORS_AT_COMMIT; }
    @Override public boolean supportsMinimumSQLGrammar() { return true; }
    @Override public boolean supportsCoreSQLGrammar() { return true; }
    @Override public boolean supportsExtendedSQLGrammar() { return false; }
    @Override public boolean supportsANSI92EntryLevelSQL() { return true; }
    @Override public boolean supportsANSI92IntermediateSQL() { return false; }
    @Override public boolean supportsANSI92FullSQL() { return false; }
    @Override public boolean supportsAlterTableWithAddColumn() { return true; }
    @Override public boolean supportsAlterTableWithDropColumn() { return true; }
    @Override public boolean supportsColumnAliasing() { return true; }
    @Override public boolean supportsGroupBy() { return true; }
    @Override public boolean supportsGroupByUnrelated() { return true; }
    @Override public boolean supportsGroupByBeyondSelect() { return true; }
    @Override public boolean supportsLikeEscapeClause() { return false; }
    @Override public boolean supportsOrderByUnrelated() { return true; }
    @Override public boolean supportsOuterJoins() { return true; }
    @Override public boolean supportsLimitedOuterJoins() { return true; }
    @Override public boolean supportsFullOuterJoins() { return false; }
    @Override public boolean supportsSubqueriesInComparisons() { return true; }
    @Override public boolean supportsSubqueriesInExists() { return true; }
    @Override public boolean supportsSubqueriesInIns() { return true; }
    @Override public boolean supportsSubqueriesInQuantifieds() { return false; }
    @Override public boolean supportsCorrelatedSubqueries() { return true; }
    @Override public boolean supportsUnion() { return true; }
    @Override public boolean supportsUnionAll() { return true; }
    @Override public boolean supportsSelectForUpdate() { return false; }
    @Override public boolean supportsStoredProcedures() { return false; }
    @Override public boolean supportsMultipleResultSets() { return false; }
    @Override public boolean supportsMultipleTransactions() { return true; }
    @Override public boolean supportsNonNullableColumns() { return true; }
    @Override public boolean supportsTableCorrelationNames() { return true; }
    @Override public boolean supportsDifferentTableCorrelationNames() { return false; }
    @Override public boolean supportsExpressionsInOrderBy() { return true; }
    @Override public boolean supportsMixedCaseIdentifiers() { return false; }
    @Override public boolean storesUpperCaseIdentifiers() { return false; }
    @Override public boolean storesLowerCaseIdentifiers() { return true; }
    @Override public boolean storesMixedCaseIdentifiers() { return false; }
    @Override public boolean supportsMixedCaseQuotedIdentifiers() { return true; }
    @Override public boolean storesUpperCaseQuotedIdentifiers() { return false; }
    @Override public boolean storesLowerCaseQuotedIdentifiers() { return false; }
    @Override public boolean storesMixedCaseQuotedIdentifiers() { return true; }
    @Override public boolean nullsAreSortedHigh() { return false; }
    @Override public boolean nullsAreSortedLow() { return true; }
    @Override public boolean nullsAreSortedAtStart() { return true; }
    @Override public boolean nullsAreSortedAtEnd() { return false; }
    @Override public boolean allProceduresAreCallable() { return false; }
    @Override public boolean allTablesAreSelectable() { return true; }
    @Override public boolean isReadOnly() { return false; }
    @Override public boolean nullPlusNonNullIsNull() { return true; }
    @Override public boolean usesLocalFiles() { return false; }
    @Override public boolean usesLocalFilePerTable() { return false; }
    @Override public boolean isCatalogAtStart() { return true; }
    @Override public boolean supportsSchemasInDataManipulation() { return false; }
    @Override public boolean supportsSchemasInProcedureCalls() { return false; }
    @Override public boolean supportsSchemasInTableDefinitions() { return false; }
    @Override public boolean supportsSchemasInIndexDefinitions() { return false; }
    @Override public boolean supportsSchemasInPrivilegeDefinitions() { return false; }
    @Override public boolean supportsCatalogsInDataManipulation() { return false; }
    @Override public boolean supportsCatalogsInProcedureCalls() { return false; }
    @Override public boolean supportsCatalogsInTableDefinitions() { return false; }
    @Override public boolean supportsCatalogsInIndexDefinitions() { return false; }
    @Override public boolean supportsCatalogsInPrivilegeDefinitions() { return false; }
    @Override public boolean supportsPositionedDelete() { return false; }
    @Override public boolean supportsPositionedUpdate() { return false; }
    @Override public boolean supportsConvert() { return false; }
    @Override public boolean supportsConvert(int fromType, int toType) { return false; }
    @Override public boolean supportsIntegrityEnhancementFacility() { return true; }
    @Override public boolean supportsOpenCursorsAcrossCommit() { return false; }
    @Override public boolean supportsOpenCursorsAcrossRollback() { return false; }
    @Override public boolean supportsOpenStatementsAcrossCommit() { return true; }
    @Override public boolean supportsOpenStatementsAcrossRollback() { return true; }
    @Override public boolean supportsMultipleOpenResults() { return false; }
    @Override public boolean supportsNamedParameters() { return false; }
    @Override public boolean supportsStatementPooling() { return false; }
    @Override public boolean supportsStoredFunctionsUsingCallSyntax() { return false; }
    @Override public boolean autoCommitFailureClosesAllResultSets() { return false; }
    @Override public boolean generatedKeyAlwaysReturned() { return false; }
    @Override public boolean locatorsUpdateCopy() { return false; }
    @Override public boolean dataDefinitionCausesTransactionCommit() { return false; }
    @Override public boolean dataDefinitionIgnoredInTransactions() { return false; }
    @Override public boolean ownUpdatesAreVisible(int type) { return false; }
    @Override public boolean ownDeletesAreVisible(int type) { return false; }
    @Override public boolean ownInsertsAreVisible(int type) { return false; }
    @Override public boolean othersUpdatesAreVisible(int type) { return false; }
    @Override public boolean othersDeletesAreVisible(int type) { return false; }
    @Override public boolean othersInsertsAreVisible(int type) { return false; }
    @Override public boolean updatesAreDetected(int type) { return false; }
    @Override public boolean deletesAreDetected(int type) { return false; }
    @Override public boolean insertsAreDetected(int type) { return false; }
    @Override public int getSQLStateType() { return sqlStateSQL; }
    @Override public RowIdLifetime getRowIdLifetime() { return RowIdLifetime.ROWID_UNSUPPORTED; }
    @Override public int getMaxBinaryLiteralLength() { return 0; }
    @Override public int getMaxCharLiteralLength() { return 0; }
    @Override public int getMaxColumnNameLength() { return 128; }
    @Override public int getMaxColumnsInGroupBy() { return 0; }
    @Override public int getMaxColumnsInIndex() { return 16; }
    @Override public int getMaxColumnsInOrderBy() { return 0; }
    @Override public int getMaxColumnsInSelect() { return 0; }
    @Override public int getMaxColumnsInTable() { return 0; }
    @Override public int getMaxConnections() { return 256; }
    @Override public int getMaxCursorNameLength() { return 0; }
    @Override public int getMaxIndexLength() { return 0; }
    @Override public int getMaxSchemaNameLength() { return 128; }
    @Override public int getMaxProcedureNameLength() { return 0; }
    @Override public int getMaxCatalogNameLength() { return 128; }
    @Override public int getMaxRowSize() { return 0; }
    @Override public boolean doesMaxRowSizeIncludeBlobs() { return true; }
    @Override public int getMaxStatementLength() { return 0; }
    @Override public int getMaxStatements() { return 0; }
    @Override public int getMaxTableNameLength() { return 128; }
    @Override public int getMaxTablesInSelect() { return 0; }
    @Override public int getMaxUserNameLength() { return 128; }

    // --- Empty ResultSets for secondary metadata methods ---

    @Override public ResultSet getProcedures(String c, String s, String p) { return emptyOrRows(List.of("PROCEDURE_CAT", "PROCEDURE_SCHEM", "PROCEDURE_NAME"), List.of()); }
    @Override public ResultSet getProcedureColumns(String c, String s, String p, String col) { return emptyOrRows(List.of("PROCEDURE_CAT", "PROCEDURE_SCHEM", "PROCEDURE_NAME", "COLUMN_NAME"), List.of()); }
    @Override public ResultSet getColumnPrivileges(String c, String s, String t, String col) { return emptyOrRows(List.of("TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME", "COLUMN_NAME"), List.of()); }
    @Override public ResultSet getTablePrivileges(String c, String s, String t) { return emptyOrRows(List.of("TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME"), List.of()); }
    @Override public ResultSet getBestRowIdentifier(String c, String s, String t, int scope, boolean nullable) { return emptyOrRows(List.of("SCOPE", "COLUMN_NAME"), List.of()); }
    @Override public ResultSet getVersionColumns(String c, String s, String t) { return emptyOrRows(List.of("SCOPE", "COLUMN_NAME"), List.of()); }
    @Override public ResultSet getImportedKeys(String c, String s, String t) { return emptyOrRows(List.of("PKTABLE_NAME", "FKTABLE_NAME"), List.of()); }
    @Override public ResultSet getExportedKeys(String c, String s, String t) { return emptyOrRows(List.of("PKTABLE_NAME", "FKTABLE_NAME"), List.of()); }
    @Override public ResultSet getCrossReference(String pc, String ps, String pt, String fc, String fs, String ft) { return emptyOrRows(List.of("PKTABLE_NAME", "FKTABLE_NAME"), List.of()); }
    @Override public ResultSet getUDTs(String c, String s, String t, int[] types) { return emptyOrRows(List.of("TYPE_CAT", "TYPE_SCHEM", "TYPE_NAME"), List.of()); }
    @Override public ResultSet getSuperTypes(String c, String s, String t) { return emptyOrRows(List.of("TYPE_CAT", "TYPE_SCHEM", "TYPE_NAME"), List.of()); }
    @Override public ResultSet getSuperTables(String c, String s, String t) { return emptyOrRows(List.of("TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME"), List.of()); }
    @Override public ResultSet getAttributes(String c, String s, String t, String a) { return emptyOrRows(List.of("TYPE_CAT", "TYPE_SCHEM", "TYPE_NAME", "ATTR_NAME"), List.of()); }
    @Override public ResultSet getClientInfoProperties() { return emptyOrRows(List.of("NAME", "MAX_LEN", "DEFAULT_VALUE", "DESCRIPTION"), List.of()); }
    @Override public ResultSet getFunctions(String c, String s, String f) { return emptyOrRows(List.of("FUNCTION_CAT", "FUNCTION_SCHEM", "FUNCTION_NAME"), List.of()); }
    @Override public ResultSet getFunctionColumns(String c, String s, String f, String col) { return emptyOrRows(List.of("FUNCTION_CAT", "FUNCTION_SCHEM", "FUNCTION_NAME", "COLUMN_NAME"), List.of()); }
    @Override public ResultSet getPseudoColumns(String c, String s, String t, String col) { return emptyOrRows(List.of("TABLE_CAT", "TABLE_SCHEM", "TABLE_NAME", "COLUMN_NAME"), List.of()); }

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

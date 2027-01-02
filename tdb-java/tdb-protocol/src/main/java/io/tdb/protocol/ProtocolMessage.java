package io.tdb.protocol;

import java.util.List;
import java.util.Objects;

/**
 * Strongly typed request and response messages for the TDB wire protocol.
 */
public sealed interface ProtocolMessage permits
        ProtocolMessage.Request, ProtocolMessage.Response {

    sealed interface Request extends ProtocolMessage permits
            PingRequest, QueryRequest, CheckpointRequest, CloseRequest,
            AuthRequest, ListFolderRequest, OpenDbRequest, SaveAsRequest, SchemaInfoRequest,
            DbUserUpsertRequest, DbUserSwitchRequest, DbUserListRequest, ParentUserCreateRequest,
            PrepareStmtRequest, ExecPreparedRequest, CloseStmtRequest,
            QueryStreamRequest, FetchBatchRequest, CloseCursorRequest,
            SessionSetScopeRequest {
    }

    sealed interface Response extends ProtocolMessage permits
            PongResponse, ResultSetResponse, UpdateOkResponse, ErrorResponse,
            AuthOkResponse, FolderListResponse, DbOpenedResponse, SchemaInfoResponse,
            DbUsersResponse, StmtPreparedResponse, StmtClosedResponse,
            StreamOpenedResponse, BatchDataResponse, CursorClosedResponse,
            ScopeSetResponse {
    }

    record PingRequest() implements Request {
        public static final PingRequest INSTANCE = new PingRequest();
    }

    record QueryRequest(String sql) implements Request {
        public QueryRequest {
            Objects.requireNonNull(sql, "sql must not be null");
        }
    }

    record PrepareStmtRequest(String sql) implements Request {
        public PrepareStmtRequest {
            Objects.requireNonNull(sql, "sql must not be null");
        }
    }

    record ExecPreparedRequest(long stmtId, List<WireValue> params) implements Request {
        public ExecPreparedRequest {
            params = List.copyOf(Objects.requireNonNull(params, "params must not be null"));
        }
    }

    record CloseStmtRequest(long stmtId) implements Request {
    }

    record StmtPreparedResponse(long stmtId, int paramCount) implements Response {
    }

    record StmtClosedResponse() implements Response {
        public static final StmtClosedResponse INSTANCE = new StmtClosedResponse();
    }

    record QueryStreamRequest(String sql, int batchSize) implements Request {
        public QueryStreamRequest {
            Objects.requireNonNull(sql, "sql must not be null");
        }
    }

    record FetchBatchRequest(long cursorId, int batchSize) implements Request {
    }

    record CloseCursorRequest(long cursorId) implements Request {
    }

    record StreamOpenedResponse(
            long cursorId,
            boolean usedIndex,
            double elapsedMs,
            boolean hasMore,
            List<String> columns,
            List<List<WireValue>> rows
    ) implements Response {
        public StreamOpenedResponse {
            columns = List.copyOf(columns);
            rows = rows.stream().map(List::copyOf).toList();
        }
    }

    record BatchDataResponse(
            boolean hasMore,
            List<List<WireValue>> rows
    ) implements Response {
        public BatchDataResponse {
            rows = rows.stream().map(List::copyOf).toList();
        }
    }

    record CursorClosedResponse() implements Response {
        public static final CursorClosedResponse INSTANCE = new CursorClosedResponse();
    }

    record SessionSetScopeRequest(
            String username,
            String role,
            String allowedTablesCsv
    ) implements Request {
        public SessionSetScopeRequest {
            Objects.requireNonNull(username, "username must not be null");
            Objects.requireNonNull(role, "role must not be null");
            allowedTablesCsv = Objects.requireNonNullElse(allowedTablesCsv, "");
        }
    }

    record ScopeSetResponse(
            String username,
            String role
    ) implements Response {
        public ScopeSetResponse {
            Objects.requireNonNull(username, "username must not be null");
            Objects.requireNonNull(role, "role must not be null");
        }
    }

    record CheckpointRequest() implements Request {
        public static final CheckpointRequest INSTANCE = new CheckpointRequest();
    }

    record CloseRequest() implements Request {
        public static final CloseRequest INSTANCE = new CloseRequest();
    }

    record PongResponse() implements Response {
        public static final PongResponse INSTANCE = new PongResponse();
    }

    record ResultSetResponse(
            List<String> columns,
            List<List<WireValue>> rows,
            boolean usedIndex,
            double elapsedMs
    ) implements Response {
        public ResultSetResponse {
            columns = List.copyOf(columns);
            rows = rows.stream().map(List::copyOf).toList();
        }
    }

    record UpdateOkResponse(
            long affectedRows,
            String message,
            double elapsedMs
    ) implements Response {
        public UpdateOkResponse {
            message = Objects.requireNonNullElse(message, "");
        }
    }

    record ErrorResponse(
            int errorCode,
            String message
    ) implements Response {
        public ErrorResponse {
            message = Objects.requireNonNullElse(message, "");
        }
    }

    record AuthRequest(String username, String password) implements Request {
        public AuthRequest {
            Objects.requireNonNull(username, "username must not be null");
            Objects.requireNonNull(password, "password must not be null");
        }
    }

    record ListFolderRequest(String folderPath) implements Request {
        public ListFolderRequest {
            folderPath = Objects.requireNonNullElse(folderPath, "");
        }
    }

    record OpenDbRequest(String dbPath, boolean createIfMissing) implements Request {
        public OpenDbRequest {
            dbPath = Objects.requireNonNullElse(dbPath, "");
        }
    }

    record SaveAsRequest(String targetDbPath) implements Request {
        public SaveAsRequest {
            Objects.requireNonNull(targetDbPath, "targetDbPath must not be null");
        }
    }

    record SchemaInfoRequest() implements Request {
        public static final SchemaInfoRequest INSTANCE = new SchemaInfoRequest();
    }

    record DbUserUpsertRequest(
            String username,
            String password,
            String role,
            String allowedTablesCsv
    ) implements Request {
        public DbUserUpsertRequest {
            Objects.requireNonNull(username, "username must not be null");
            Objects.requireNonNull(password, "password must not be null");
            Objects.requireNonNull(role, "role must not be null");
            allowedTablesCsv = Objects.requireNonNullElse(allowedTablesCsv, "");
        }
    }

    record DbUserSwitchRequest(
            String username,
            String password,
            boolean resetToParent,
            String parentRole
    ) implements Request {
        public DbUserSwitchRequest {
            Objects.requireNonNull(username, "username must not be null");
            password = Objects.requireNonNullElse(password, "");
            parentRole = Objects.requireNonNullElse(parentRole, "");
        }
    }

    record DbUserListRequest() implements Request {
        public static final DbUserListRequest INSTANCE = new DbUserListRequest();
    }

    record ParentUserCreateRequest(
            String username,
            String password,
            String role
    ) implements Request {
        public ParentUserCreateRequest {
            Objects.requireNonNull(username, "username must not be null");
            Objects.requireNonNull(password, "password must not be null");
            Objects.requireNonNull(role, "role must not be null");
        }
    }

    record DbUsersResponse(String usersJson) implements Response {
        public DbUsersResponse {
            usersJson = Objects.requireNonNullElse(usersJson, "[]");
        }
    }

    record AuthOkResponse(String role) implements Response {
        public AuthOkResponse {
            role = Objects.requireNonNullElse(role, "");
        }
    }

    record DbFileEntry(
            String name,
            String fullPath,
            long sizeBytes,
            long lastModifiedMs
    ) {
        public DbFileEntry {
            Objects.requireNonNull(name, "name must not be null");
            Objects.requireNonNull(fullPath, "fullPath must not be null");
        }
    }

    record FolderListResponse(
            String resolvedFolder,
            List<DbFileEntry> files
    ) implements Response {
        public FolderListResponse {
            resolvedFolder = Objects.requireNonNullElse(resolvedFolder, "");
            files = List.copyOf(files);
        }
    }

    record DbOpenedResponse(
            String activePath,
            boolean isTemporary
    ) implements Response {
        public DbOpenedResponse {
            activePath = Objects.requireNonNullElse(activePath, "");
        }
    }

    record ColumnSchema(
            String name,
            DataType type,
            boolean nullable,
            boolean primaryKey,
            boolean indexed
    ) {
        public ColumnSchema {
            Objects.requireNonNull(name, "name must not be null");
            Objects.requireNonNull(type, "type must not be null");
        }
    }

    record TableSchema(
            String name,
            List<ColumnSchema> columns
    ) {
        public TableSchema {
            Objects.requireNonNull(name, "name must not be null");
            columns = List.copyOf(columns);
        }
    }

    record IndexSchema(
            String name,
            String tableName,
            String columnName,
            DataType keyType,
            boolean unique
    ) {
        public IndexSchema {
            Objects.requireNonNull(name, "name must not be null");
            Objects.requireNonNull(tableName, "tableName must not be null");
            Objects.requireNonNull(columnName, "columnName must not be null");
            Objects.requireNonNull(keyType, "keyType must not be null");
        }
    }

    record ViewSchema(
            String name,
            String definition
    ) {
        public ViewSchema {
            Objects.requireNonNull(name, "name must not be null");
            definition = Objects.requireNonNullElse(definition, "");
        }
    }

    record SchemaInfoResponse(
            String activePath,
            boolean isTemporary,
            long sizeBytes,
            List<TableSchema> tables,
            List<IndexSchema> indexes,
            List<ViewSchema> views
    ) implements Response {
        public SchemaInfoResponse {
            activePath = Objects.requireNonNullElse(activePath, "");
            tables = List.copyOf(tables);
            indexes = List.copyOf(indexes);
            views = List.copyOf(views);
        }
    }
}

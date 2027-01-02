package io.tdb.protocol;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Objects;

/**
 * Encodes and decodes typed {@link ProtocolMessage} instances to and from binary {@link Frame}s.
 */
public final class ProtocolCodec {

    private static final byte[] EMPTY = new byte[0];

    private ProtocolCodec() {
    }

    public static Frame encode(ProtocolMessage message) throws ProtocolException {
        Objects.requireNonNull(message, "message must not be null");
        return switch (message) {
            case ProtocolMessage.PingRequest _ -> new Frame(OpCode.PING, EMPTY);
            case ProtocolMessage.QueryRequest req -> {
                byte[] utf8 = req.sql().getBytes(StandardCharsets.UTF_8);
                checkPayloadSize(utf8.length);
                yield new Frame(OpCode.QUERY, utf8);
            }
            case ProtocolMessage.CheckpointRequest _ -> new Frame(OpCode.CHECKPOINT, EMPTY);
            case ProtocolMessage.CloseRequest _ -> new Frame(OpCode.CLOSE, EMPTY);
            case ProtocolMessage.AuthRequest req -> encodeAuth(req);
            case ProtocolMessage.ListFolderRequest req -> encodeSingleString(OpCode.LIST_FOLDER, req.folderPath());
            case ProtocolMessage.OpenDbRequest req -> encodeOpenDb(req);
            case ProtocolMessage.SaveAsRequest req -> encodeSingleString(OpCode.SAVE_AS, req.targetDbPath());
            case ProtocolMessage.SchemaInfoRequest _ -> new Frame(OpCode.SCHEMA_INFO, EMPTY);
            case ProtocolMessage.DbUserUpsertRequest req -> encodeDbUserUpsert(req);
            case ProtocolMessage.DbUserSwitchRequest req -> encodeDbUserSwitch(req);
            case ProtocolMessage.DbUserListRequest _ -> new Frame(OpCode.DB_USER_LIST, EMPTY);
            case ProtocolMessage.ParentUserCreateRequest req -> encodeParentUserCreate(req);
            case ProtocolMessage.PrepareStmtRequest req -> encodeSingleString(OpCode.PREPARE_STMT, req.sql());
            case ProtocolMessage.ExecPreparedRequest req -> encodeExecPrepared(req);
            case ProtocolMessage.CloseStmtRequest req -> encodeLongPayload(OpCode.CLOSE_STMT, req.stmtId());
            case ProtocolMessage.QueryStreamRequest req -> encodeQueryStream(req);
            case ProtocolMessage.FetchBatchRequest req -> encodeFetchBatch(req);
            case ProtocolMessage.CloseCursorRequest req -> encodeLongPayload(OpCode.CLOSE_CURSOR, req.cursorId());
            case ProtocolMessage.SessionSetScopeRequest req -> encodeSessionSetScope(req);
            case ProtocolMessage.PongResponse _ -> new Frame(OpCode.PONG, EMPTY);
            case ProtocolMessage.ResultSetResponse rs -> encodeResultSet(rs);
            case ProtocolMessage.UpdateOkResponse upd -> encodeUpdateOk(upd);
            case ProtocolMessage.AuthOkResponse ok -> encodeSingleString(OpCode.AUTH_OK, ok.role());
            case ProtocolMessage.FolderListResponse fl -> encodeFolderList(fl);
            case ProtocolMessage.DbOpenedResponse opened -> encodeDbOpened(opened);
            case ProtocolMessage.SchemaInfoResponse schema -> encodeSchemaInfo(schema);
            case ProtocolMessage.DbUsersResponse users -> encodeSingleString(OpCode.DB_USERS_RESPONSE, users.usersJson());
            case ProtocolMessage.StmtPreparedResponse prep -> encodeStmtPrepared(prep);
            case ProtocolMessage.StmtClosedResponse _ -> new Frame(OpCode.STMT_CLOSED, EMPTY);
            case ProtocolMessage.StreamOpenedResponse so -> encodeStreamOpened(so);
            case ProtocolMessage.BatchDataResponse bd -> encodeBatchData(bd);
            case ProtocolMessage.CursorClosedResponse _ -> new Frame(OpCode.CURSOR_CLOSED, EMPTY);
            case ProtocolMessage.ScopeSetResponse ss -> encodeScopeSet(ss);
            case ProtocolMessage.ErrorResponse err -> encodeError(err);
        };
    }

    public static ProtocolMessage.Request decodeRequest(Frame frame) throws ProtocolException {
        Objects.requireNonNull(frame, "frame must not be null");
        byte[] payload = frame.payloadUnsafe();
        return switch (frame.opCode()) {
            case OpCode.PING -> {
                requireEmptyPayload(payload, "PING");
                yield ProtocolMessage.PingRequest.INSTANCE;
            }
            case OpCode.QUERY -> new ProtocolMessage.QueryRequest(new String(payload, StandardCharsets.UTF_8));
            case OpCode.CHECKPOINT -> {
                requireEmptyPayload(payload, "CHECKPOINT");
                yield ProtocolMessage.CheckpointRequest.INSTANCE;
            }
            case OpCode.CLOSE -> {
                requireEmptyPayload(payload, "CLOSE");
                yield ProtocolMessage.CloseRequest.INSTANCE;
            }
            case OpCode.AUTH -> decodeAuth(payload);
            case OpCode.LIST_FOLDER -> new ProtocolMessage.ListFolderRequest(decodeSingleString(payload, "LIST_FOLDER"));
            case OpCode.OPEN_DB -> decodeOpenDb(payload);
            case OpCode.SAVE_AS -> new ProtocolMessage.SaveAsRequest(decodeSingleString(payload, "SAVE_AS"));
            case OpCode.SCHEMA_INFO -> {
                requireEmptyPayload(payload, "SCHEMA_INFO");
                yield ProtocolMessage.SchemaInfoRequest.INSTANCE;
            }
            case OpCode.DB_USER_UPSERT -> decodeDbUserUpsert(payload);
            case OpCode.DB_USER_SWITCH -> decodeDbUserSwitch(payload);
            case OpCode.DB_USER_LIST -> {
                requireEmptyPayload(payload, "DB_USER_LIST");
                yield ProtocolMessage.DbUserListRequest.INSTANCE;
            }
            case OpCode.PARENT_USER_CREATE -> decodeParentUserCreate(payload);
            case OpCode.PREPARE_STMT -> new ProtocolMessage.PrepareStmtRequest(decodeSingleString(payload, "PREPARE_STMT"));
            case OpCode.EXEC_PREPARED -> decodeExecPrepared(payload);
            case OpCode.CLOSE_STMT -> new ProtocolMessage.CloseStmtRequest(decodeLongPayload(payload, "CLOSE_STMT"));
            case OpCode.QUERY_STREAM -> decodeQueryStream(payload);
            case OpCode.FETCH_BATCH -> decodeFetchBatch(payload);
            case OpCode.CLOSE_CURSOR -> new ProtocolMessage.CloseCursorRequest(decodeLongPayload(payload, "CLOSE_CURSOR"));
            case OpCode.SESSION_SET_SCOPE -> decodeSessionSetScope(payload);
            default -> throw new ProtocolException(
                    "Unexpected request OpCode: 0x" + Integer.toHexString(Byte.toUnsignedInt(frame.opCode())));
        };
    }

    public static ProtocolMessage.Response decodeResponse(Frame frame) throws ProtocolException {
        Objects.requireNonNull(frame, "frame must not be null");
        byte[] payload = frame.payloadUnsafe();
        return switch (frame.opCode()) {
            case OpCode.PONG -> {
                requireEmptyPayload(payload, "PONG");
                yield ProtocolMessage.PongResponse.INSTANCE;
            }
            case OpCode.RESULT_SET -> decodeResultSet(payload);
            case OpCode.UPDATE_OK -> decodeUpdateOk(payload);
            case OpCode.AUTH_OK -> new ProtocolMessage.AuthOkResponse(decodeSingleString(payload, "AUTH_OK"));
            case OpCode.FOLDER_LIST -> decodeFolderList(payload);
            case OpCode.DB_OPENED -> decodeDbOpened(payload);
            case OpCode.SCHEMA_INFO_RESPONSE -> decodeSchemaInfo(payload);
            case OpCode.DB_USERS_RESPONSE -> new ProtocolMessage.DbUsersResponse(decodeSingleString(payload, "DB_USERS_RESPONSE"));
            case OpCode.STMT_PREPARED -> decodeStmtPrepared(payload);
            case OpCode.STMT_CLOSED -> {
                requireEmptyPayload(payload, "STMT_CLOSED");
                yield ProtocolMessage.StmtClosedResponse.INSTANCE;
            }
            case OpCode.STREAM_OPENED -> decodeStreamOpened(payload);
            case OpCode.BATCH_DATA -> decodeBatchData(payload);
            case OpCode.CURSOR_CLOSED -> {
                requireEmptyPayload(payload, "CURSOR_CLOSED");
                yield ProtocolMessage.CursorClosedResponse.INSTANCE;
            }
            case OpCode.SCOPE_SET -> decodeScopeSet(payload);
            case OpCode.ERROR -> decodeError(payload);
            default -> throw new ProtocolException(
                    "Unexpected response OpCode: 0x" + Integer.toHexString(Byte.toUnsignedInt(frame.opCode())));
        };
    }

    private static Frame encodeResultSet(ProtocolMessage.ResultSetResponse rs) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(256);
            DataOutputStream dos = new DataOutputStream(baos);

            dos.writeByte(rs.usedIndex() ? 1 : 0);
            dos.writeDouble(rs.elapsedMs());

            List<String> columns = rs.columns();
            dos.writeInt(columns.size());
            for (String col : columns) {
                writeString(dos, col);
            }

            List<List<WireValue>> rows = rs.rows();
            dos.writeInt(rows.size());
            for (List<WireValue> row : rows) {
                if (row.size() != columns.size()) {
                    throw new ProtocolException(
                            "Row column count mismatch: expected " + columns.size() + ", got " + row.size());
                }
                for (WireValue cell : row) {
                    writeValue(dos, cell);
                }
            }

            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.RESULT_SET, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode RESULT_SET", e);
        }
    }

    private static ProtocolMessage.ResultSetResponse decodeResultSet(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);

        boolean usedIndex = readByte(buf) != 0;
        double elapsedMs = readDouble(buf);

        int numCols = readNonNegativeInt(buf, "numCols");
        if (numCols > buf.remaining() / 4) {
            throw new ProtocolException("Declared column count exceeds remaining payload: " + numCols);
        }
        List<String> columns = new ArrayList<>(numCols);
        for (int c = 0; c < numCols; c++) {
            columns.add(readString(buf));
        }

        int numRows = readNonNegativeInt(buf, "numRows");
        if (numCols == 0 && numRows > 0) {
            throw new ProtocolException("Declared non-zero rows (" + numRows + ") with zero columns");
        }
        if (numCols > 0 && (long) numRows * numCols > buf.remaining()) {
            throw new ProtocolException("Declared row/cell count exceeds remaining payload: rows="
                    + numRows + ", cols=" + numCols);
        }

        List<List<WireValue>> rows = new ArrayList<>(numRows);
        for (int r = 0; r < numRows; r++) {
            List<WireValue> row = new ArrayList<>(numCols);
            for (int c = 0; c < numCols; c++) {
                row.add(readValue(buf));
            }
            rows.add(row);
        }

        ensureFullyConsumed(buf, "RESULT_SET");
        return new ProtocolMessage.ResultSetResponse(columns, rows, usedIndex, elapsedMs);
    }

    private static Frame encodeUpdateOk(ProtocolMessage.UpdateOkResponse upd) throws ProtocolException {
        try {
            byte[] msgBytes = upd.message().getBytes(StandardCharsets.UTF_8);
            int totalSize = 8 + 8 + 4 + msgBytes.length;
            checkPayloadSize(totalSize);

            ByteBuffer buf = ByteBuffer.allocate(totalSize);
            buf.putLong(upd.affectedRows());
            buf.putDouble(upd.elapsedMs());
            buf.putInt(msgBytes.length);
            buf.put(msgBytes);
            return new Frame(OpCode.UPDATE_OK, buf.array());
        } catch (IllegalArgumentException e) {
            throw new ProtocolException("Failed to encode UPDATE_OK", e);
        }
    }

    private static ProtocolMessage.UpdateOkResponse decodeUpdateOk(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        long affectedRows = readLong(buf);
        double elapsedMs = readDouble(buf);
        String message = readString(buf);
        ensureFullyConsumed(buf, "UPDATE_OK");
        return new ProtocolMessage.UpdateOkResponse(affectedRows, message, elapsedMs);
    }

    private static Frame encodeError(ProtocolMessage.ErrorResponse err) throws ProtocolException {
        byte[] msgBytes = err.message().getBytes(StandardCharsets.UTF_8);
        int totalSize = 4 + 4 + msgBytes.length;
        checkPayloadSize(totalSize);

        ByteBuffer buf = ByteBuffer.allocate(totalSize);
        buf.putInt(err.errorCode());
        buf.putInt(msgBytes.length);
        buf.put(msgBytes);
        return new Frame(OpCode.ERROR, buf.array());
    }

    private static ProtocolMessage.ErrorResponse decodeError(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        int errorCode = readInt(buf);
        String message = readString(buf);
        ensureFullyConsumed(buf, "ERROR");
        return new ProtocolMessage.ErrorResponse(errorCode, message);
    }

    private static Frame encodeSingleString(byte opCode, String value) throws ProtocolException {
        byte[] bytes = value.getBytes(StandardCharsets.UTF_8);
        int totalSize = 4 + bytes.length;
        checkPayloadSize(totalSize);
        ByteBuffer buf = ByteBuffer.allocate(totalSize);
        buf.putInt(bytes.length);
        buf.put(bytes);
        return new Frame(opCode, buf.array());
    }

    private static String decodeSingleString(byte[] payload, String opName) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String value = readString(buf);
        ensureFullyConsumed(buf, opName);
        return value;
    }

    private static Frame encodeAuth(ProtocolMessage.AuthRequest req) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(64);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, req.username());
            writeString(dos, req.password());
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.AUTH, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode AUTH", e);
        }
    }

    private static ProtocolMessage.AuthRequest decodeAuth(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String username = readString(buf);
        String password = readString(buf);
        ensureFullyConsumed(buf, "AUTH");
        return new ProtocolMessage.AuthRequest(username, password);
    }

    private static Frame encodeOpenDb(ProtocolMessage.OpenDbRequest req) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(64);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, req.dbPath());
            dos.writeByte(req.createIfMissing() ? 1 : 0);
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.OPEN_DB, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode OPEN_DB", e);
        }
    }

    private static ProtocolMessage.OpenDbRequest decodeOpenDb(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String dbPath = readString(buf);
        boolean createIfMissing = readByte(buf) != 0;
        ensureFullyConsumed(buf, "OPEN_DB");
        return new ProtocolMessage.OpenDbRequest(dbPath, createIfMissing);
    }

    private static Frame encodeFolderList(ProtocolMessage.FolderListResponse fl) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(256);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, fl.resolvedFolder());
            dos.writeInt(fl.files().size());
            for (ProtocolMessage.DbFileEntry entry : fl.files()) {
                writeString(dos, entry.name());
                writeString(dos, entry.fullPath());
                dos.writeLong(entry.sizeBytes());
                dos.writeLong(entry.lastModifiedMs());
            }
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.FOLDER_LIST, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode FOLDER_LIST", e);
        }
    }

    private static ProtocolMessage.FolderListResponse decodeFolderList(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String resolvedFolder = readString(buf);
        int count = readNonNegativeInt(buf, "fileCount");
        if (count > buf.remaining() / 24) {
            throw new ProtocolException("Declared file count exceeds remaining payload: " + count);
        }
        List<ProtocolMessage.DbFileEntry> files = new ArrayList<>(count);
        for (int i = 0; i < count; i++) {
            String name = readString(buf);
            String fullPath = readString(buf);
            long sizeBytes = readLong(buf);
            long lastModifiedMs = readLong(buf);
            files.add(new ProtocolMessage.DbFileEntry(name, fullPath, sizeBytes, lastModifiedMs));
        }
        ensureFullyConsumed(buf, "FOLDER_LIST");
        return new ProtocolMessage.FolderListResponse(resolvedFolder, files);
    }

    private static Frame encodeDbOpened(ProtocolMessage.DbOpenedResponse opened) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(64);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, opened.activePath());
            dos.writeByte(opened.isTemporary() ? 1 : 0);
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.DB_OPENED, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode DB_OPENED", e);
        }
    }

    private static ProtocolMessage.DbOpenedResponse decodeDbOpened(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String activePath = readString(buf);
        boolean isTemporary = readByte(buf) != 0;
        ensureFullyConsumed(buf, "DB_OPENED");
        return new ProtocolMessage.DbOpenedResponse(activePath, isTemporary);
    }

    private static Frame encodeSchemaInfo(ProtocolMessage.SchemaInfoResponse schema) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(256);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, schema.activePath());
            dos.writeByte(schema.isTemporary() ? 1 : 0);
            dos.writeLong(schema.sizeBytes());

            dos.writeInt(schema.tables().size());
            for (ProtocolMessage.TableSchema table : schema.tables()) {
                writeString(dos, table.name());
                dos.writeInt(table.columns().size());
                for (ProtocolMessage.ColumnSchema col : table.columns()) {
                    writeString(dos, col.name());
                    dos.writeByte(col.type().tag());
                    dos.writeByte(col.nullable() ? 1 : 0);
                    dos.writeByte(col.primaryKey() ? 1 : 0);
                    dos.writeByte(col.indexed() ? 1 : 0);
                }
            }

            dos.writeInt(schema.indexes().size());
            for (ProtocolMessage.IndexSchema idx : schema.indexes()) {
                writeString(dos, idx.name());
                writeString(dos, idx.tableName());
                writeString(dos, idx.columnName());
                dos.writeByte(idx.keyType().tag());
                dos.writeByte(idx.unique() ? 1 : 0);
            }

            dos.writeInt(schema.views().size());
            for (ProtocolMessage.ViewSchema view : schema.views()) {
                writeString(dos, view.name());
                writeString(dos, view.definition());
            }

            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.SCHEMA_INFO_RESPONSE, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode SCHEMA_INFO_RESPONSE", e);
        }
    }

    private static ProtocolMessage.SchemaInfoResponse decodeSchemaInfo(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String activePath = readString(buf);
        boolean isTemporary = readByte(buf) != 0;
        long sizeBytes = readLong(buf);

        int tableCount = readNonNegativeInt(buf, "tableCount");
        if (tableCount > buf.remaining() / 8) {
            throw new ProtocolException("Declared table count exceeds remaining payload: " + tableCount);
        }
        List<ProtocolMessage.TableSchema> tables = new ArrayList<>(tableCount);
        for (int t = 0; t < tableCount; t++) {
            String tName = readString(buf);
            int colCount = readNonNegativeInt(buf, "colCount");
            if (colCount > buf.remaining() / 8) {
                throw new ProtocolException("Declared column count exceeds remaining payload: " + colCount);
            }
            List<ProtocolMessage.ColumnSchema> cols = new ArrayList<>(colCount);
            for (int c = 0; c < colCount; c++) {
                String cName = readString(buf);
                DataType type = DataType.fromTag(readByte(buf));
                boolean nullable = readByte(buf) != 0;
                boolean primaryKey = readByte(buf) != 0;
                boolean indexed = readByte(buf) != 0;
                cols.add(new ProtocolMessage.ColumnSchema(cName, type, nullable, primaryKey, indexed));
            }
            tables.add(new ProtocolMessage.TableSchema(tName, cols));
        }

        int indexCount = readNonNegativeInt(buf, "indexCount");
        if (indexCount > buf.remaining() / 14) {
            throw new ProtocolException("Declared index count exceeds remaining payload: " + indexCount);
        }
        List<ProtocolMessage.IndexSchema> indexes = new ArrayList<>(indexCount);
        for (int i = 0; i < indexCount; i++) {
            String iName = readString(buf);
            String tName = readString(buf);
            String cName = readString(buf);
            DataType keyType = DataType.fromTag(readByte(buf));
            boolean unique = readByte(buf) != 0;
            indexes.add(new ProtocolMessage.IndexSchema(iName, tName, cName, keyType, unique));
        }

        int viewCount = readNonNegativeInt(buf, "viewCount");
        if (viewCount > buf.remaining() / 8) {
            throw new ProtocolException("Declared view count exceeds remaining payload: " + viewCount);
        }
        List<ProtocolMessage.ViewSchema> views = new ArrayList<>(viewCount);
        for (int v = 0; v < viewCount; v++) {
            String vName = readString(buf);
            String def = readString(buf);
            views.add(new ProtocolMessage.ViewSchema(vName, def));
        }

        ensureFullyConsumed(buf, "SCHEMA_INFO_RESPONSE");
        return new ProtocolMessage.SchemaInfoResponse(activePath, isTemporary, sizeBytes, tables, indexes, views);
    }

    private static void writeString(DataOutputStream dos, String value) throws IOException {
        byte[] bytes = value.getBytes(StandardCharsets.UTF_8);
        dos.writeInt(bytes.length);
        dos.write(bytes);
    }

    private static void writeValue(DataOutputStream dos, WireValue value) throws IOException {
        switch (value) {
            case WireValue.NullValue _ -> dos.writeByte(DataType.NULL.tag());
            case WireValue.IntValue iv -> {
                dos.writeByte(DataType.INT64.tag());
                dos.writeLong(iv.value());
            }
            case WireValue.DoubleValue dv -> {
                dos.writeByte(DataType.DOUBLE.tag());
                dos.writeDouble(dv.value());
            }
            case WireValue.StringValue sv -> {
                dos.writeByte(DataType.VARCHAR.tag());
                writeString(dos, sv.value());
            }
            case WireValue.BoolValue bv -> {
                dos.writeByte(DataType.BOOL.tag());
                dos.writeByte(bv.value() ? 1 : 0);
            }
            case WireValue.BlobValue bl -> {
                dos.writeByte(DataType.BLOB.tag());
                byte[] bytes = bl.value();
                dos.writeInt(bytes.length);
                dos.write(bytes);
            }
            case WireValue.TimestampValue ts -> {
                dos.writeByte(DataType.TIMESTAMP.tag());
                dos.writeLong(ts.microsSinceEpoch());
            }
            case WireValue.DateValue dt -> {
                dos.writeByte(DataType.DATE.tag());
                dos.writeInt(dt.daysSinceEpoch());
            }
            case WireValue.JsonValue jv -> {
                dos.writeByte(DataType.JSON.tag());
                writeString(dos, jv.value());
            }
            case WireValue.NumericValue nv -> {
                dos.writeByte(DataType.NUMERIC.tag());
                writeString(dos, nv.value());
            }
            case WireValue.UuidValue uv -> {
                dos.writeByte(DataType.UUID.tag());
                java.util.UUID parsed = java.util.UUID.fromString(uv.value());
                dos.writeInt(16);
                dos.writeLong(parsed.getMostSignificantBits());
                dos.writeLong(parsed.getLeastSignificantBits());
            }
        }
    }

    private static WireValue readValue(ByteBuffer buf) throws ProtocolException {
        DataType type = DataType.fromTag(readByte(buf));
        return switch (type) {
            case NULL -> WireValue.NullValue.INSTANCE;
            case INT64 -> new WireValue.IntValue(readLong(buf));
            case DOUBLE -> new WireValue.DoubleValue(readDouble(buf));
            case VARCHAR -> new WireValue.StringValue(readString(buf));
            case BOOL -> new WireValue.BoolValue(readByte(buf) != 0);
            case BLOB -> {
                int len = readNonNegativeInt(buf, "blob length");
                if (len > buf.remaining()) {
                    throw new ProtocolException(
                            "Blob length " + len + " exceeds remaining payload bytes " + buf.remaining());
                }
                byte[] bytes = new byte[len];
                if (len > 0) {
                    buf.get(bytes);
                }
                yield new WireValue.BlobValue(bytes);
            }
            case TIMESTAMP -> new WireValue.TimestampValue(readLong(buf));
            case DATE -> new WireValue.DateValue(readInt(buf));
            case JSON -> new WireValue.JsonValue(readString(buf));
            case NUMERIC -> new WireValue.NumericValue(readString(buf));
            case UUID -> {
                int len = readNonNegativeInt(buf, "uuid length");
                if (len != 16 || len > buf.remaining()) {
                    throw new ProtocolException("Invalid UUID wire length: " + len);
                }
                long msb = buf.getLong();
                long lsb = buf.getLong();
                yield new WireValue.UuidValue(new java.util.UUID(msb, lsb).toString());
            }
        };
    }

    private static byte readByte(ByteBuffer buf) throws ProtocolException {
        if (buf.remaining() < 1) {
            throw new ProtocolException("Truncated payload while reading byte");
        }
        return buf.get();
    }

    private static int readInt(ByteBuffer buf) throws ProtocolException {
        if (buf.remaining() < 4) {
            throw new ProtocolException("Truncated payload while reading int32");
        }
        return buf.getInt();
    }

    private static int readNonNegativeInt(ByteBuffer buf, String field) throws ProtocolException {
        int val = readInt(buf);
        if (val < 0) {
            throw new ProtocolException("Negative " + field + ": " + val);
        }
        return val;
    }

    private static long readLong(ByteBuffer buf) throws ProtocolException {
        if (buf.remaining() < 8) {
            throw new ProtocolException("Truncated payload while reading int64");
        }
        return buf.getLong();
    }

    private static double readDouble(ByteBuffer buf) throws ProtocolException {
        if (buf.remaining() < 8) {
            throw new ProtocolException("Truncated payload while reading double");
        }
        return buf.getDouble();
    }

    private static String readString(ByteBuffer buf) throws ProtocolException {
        int len = readNonNegativeInt(buf, "string length");
        if (len > buf.remaining()) {
            throw new ProtocolException(
                    "String length " + len + " exceeds remaining payload bytes " + buf.remaining());
        }
        if (len == 0) {
            return "";
        }
        byte[] bytes = new byte[len];
        buf.get(bytes);
        return new String(bytes, StandardCharsets.UTF_8);
    }

    private static void requireEmptyPayload(byte[] payload, String opName) throws ProtocolException {
        if (payload.length != 0) {
            throw new ProtocolException(opName + " frame must have empty payload, got " + payload.length + " bytes");
        }
    }

    private static void ensureFullyConsumed(ByteBuffer buf, String opName) throws ProtocolException {
        if (buf.hasRemaining()) {
            throw new ProtocolException(
                    opName + " frame has " + buf.remaining() + " trailing unread bytes");
        }
    }

    private static void checkPayloadSize(int size) throws ProtocolException {
        if (size < 0 || size > FrameCodec.MAX_PAYLOAD_LENGTH) {
            throw new ProtocolException(
                    "Encoded payload size " + size + " exceeds maximum " + FrameCodec.MAX_PAYLOAD_LENGTH);
        }
    }

    private static Frame encodeDbUserUpsert(ProtocolMessage.DbUserUpsertRequest req) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(128);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, req.username());
            writeString(dos, req.password());
            writeString(dos, req.role());
            writeString(dos, req.allowedTablesCsv());
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.DB_USER_UPSERT, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode DB_USER_UPSERT", e);
        }
    }

    private static ProtocolMessage.DbUserUpsertRequest decodeDbUserUpsert(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String username = readString(buf);
        String password = readString(buf);
        String role = readString(buf);
        String allowedTablesCsv = readString(buf);
        ensureFullyConsumed(buf, "DB_USER_UPSERT");
        return new ProtocolMessage.DbUserUpsertRequest(username, password, role, allowedTablesCsv);
    }

    private static Frame encodeDbUserSwitch(ProtocolMessage.DbUserSwitchRequest req) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(96);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, req.username());
            writeString(dos, req.password());
            dos.writeByte(req.resetToParent() ? 1 : 0);
            writeString(dos, req.parentRole());
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.DB_USER_SWITCH, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode DB_USER_SWITCH", e);
        }
    }

    private static ProtocolMessage.DbUserSwitchRequest decodeDbUserSwitch(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String username = readString(buf);
        String password = readString(buf);
        boolean resetToParent = readByte(buf) != 0;
        String parentRole = readString(buf);
        ensureFullyConsumed(buf, "DB_USER_SWITCH");
        return new ProtocolMessage.DbUserSwitchRequest(username, password, resetToParent, parentRole);
    }

    private static Frame encodeParentUserCreate(ProtocolMessage.ParentUserCreateRequest req) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(96);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, req.username());
            writeString(dos, req.password());
            writeString(dos, req.role());
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.PARENT_USER_CREATE, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode PARENT_USER_CREATE", e);
        }
    }

    private static ProtocolMessage.ParentUserCreateRequest decodeParentUserCreate(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String username = readString(buf);
        String password = readString(buf);
        String role = readString(buf);
        ensureFullyConsumed(buf, "PARENT_USER_CREATE");
        return new ProtocolMessage.ParentUserCreateRequest(username, password, role);
    }

    private static Frame encodeLongPayload(byte opCode, long value) {
        ByteBuffer buf = ByteBuffer.allocate(8);
        buf.putLong(value);
        return new Frame(opCode, buf.array());
    }

    private static long decodeLongPayload(byte[] payload, String opName) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        long value = readLong(buf);
        ensureFullyConsumed(buf, opName);
        return value;
    }

    private static Frame encodeStmtPrepared(ProtocolMessage.StmtPreparedResponse resp) {
        ByteBuffer buf = ByteBuffer.allocate(12);
        buf.putLong(resp.stmtId());
        buf.putInt(resp.paramCount());
        return new Frame(OpCode.STMT_PREPARED, buf.array());
    }

    private static ProtocolMessage.StmtPreparedResponse decodeStmtPrepared(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        long stmtId = readLong(buf);
        int paramCount = readNonNegativeInt(buf, "paramCount");
        ensureFullyConsumed(buf, "STMT_PREPARED");
        return new ProtocolMessage.StmtPreparedResponse(stmtId, paramCount);
    }

    private static Frame encodeExecPrepared(ProtocolMessage.ExecPreparedRequest req) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(128);
            DataOutputStream dos = new DataOutputStream(baos);
            dos.writeLong(req.stmtId());
            dos.writeInt(req.params().size());
            for (WireValue val : req.params()) {
                writeValue(dos, val);
            }
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.EXEC_PREPARED, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode EXEC_PREPARED", e);
        }
    }

    private static ProtocolMessage.ExecPreparedRequest decodeExecPrepared(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        long stmtId = readLong(buf);
        int count = readNonNegativeInt(buf, "paramCount");
        if (count > buf.remaining()) {
            throw new ProtocolException("Declared param count exceeds remaining payload: " + count);
        }
        List<WireValue> params = new ArrayList<>(count);
        for (int i = 0; i < count; i++) {
            params.add(readValue(buf));
        }
        ensureFullyConsumed(buf, "EXEC_PREPARED");
        return new ProtocolMessage.ExecPreparedRequest(stmtId, params);
    }

    private static Frame encodeQueryStream(ProtocolMessage.QueryStreamRequest req) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(64);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, req.sql());
            dos.writeInt(req.batchSize());
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.QUERY_STREAM, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode QUERY_STREAM", e);
        }
    }

    private static ProtocolMessage.QueryStreamRequest decodeQueryStream(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String sql = readString(buf);
        int batchSize = readInt(buf);
        ensureFullyConsumed(buf, "QUERY_STREAM");
        return new ProtocolMessage.QueryStreamRequest(sql, batchSize);
    }

    private static Frame encodeFetchBatch(ProtocolMessage.FetchBatchRequest req) {
        ByteBuffer buf = ByteBuffer.allocate(12);
        buf.putLong(req.cursorId());
        buf.putInt(req.batchSize());
        return new Frame(OpCode.FETCH_BATCH, buf.array());
    }

    private static ProtocolMessage.FetchBatchRequest decodeFetchBatch(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        long cursorId = readLong(buf);
        int batchSize = readInt(buf);
        ensureFullyConsumed(buf, "FETCH_BATCH");
        return new ProtocolMessage.FetchBatchRequest(cursorId, batchSize);
    }

    private static Frame encodeStreamOpened(ProtocolMessage.StreamOpenedResponse resp) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(256);
            DataOutputStream dos = new DataOutputStream(baos);
            dos.writeLong(resp.cursorId());
            dos.writeByte(resp.usedIndex() ? 1 : 0);
            dos.writeDouble(resp.elapsedMs());
            dos.writeByte(resp.hasMore() ? 1 : 0);
            dos.writeInt(resp.columns().size());
            for (String col : resp.columns()) {
                writeString(dos, col);
            }
            dos.writeInt(resp.rows().size());
            for (List<WireValue> row : resp.rows()) {
                for (WireValue val : row) {
                    writeValue(dos, val);
                }
            }
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.STREAM_OPENED, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode STREAM_OPENED", e);
        }
    }

    private static ProtocolMessage.StreamOpenedResponse decodeStreamOpened(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        long cursorId = readLong(buf);
        boolean usedIndex = readByte(buf) != 0;
        double elapsedMs = readDouble(buf);
        boolean hasMore = readByte(buf) != 0;
        int colCount = readNonNegativeInt(buf, "numCols");
        List<String> columns = new ArrayList<>(colCount);
        for (int c = 0; c < colCount; c++) {
            columns.add(readString(buf));
        }
        int rowCount = readNonNegativeInt(buf, "numRows");
        List<List<WireValue>> rows = new ArrayList<>(rowCount);
        for (int r = 0; r < rowCount; r++) {
            List<WireValue> row = new ArrayList<>(colCount);
            for (int c = 0; c < colCount; c++) {
                row.add(readValue(buf));
            }
            rows.add(row);
        }
        ensureFullyConsumed(buf, "STREAM_OPENED");
        return new ProtocolMessage.StreamOpenedResponse(cursorId, usedIndex, elapsedMs, hasMore, columns, rows);
    }

    private static Frame encodeBatchData(ProtocolMessage.BatchDataResponse resp) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(256);
            DataOutputStream dos = new DataOutputStream(baos);
            dos.writeByte(resp.hasMore() ? 1 : 0);
            dos.writeInt(resp.rows().size());
            for (List<WireValue> row : resp.rows()) {
                for (WireValue val : row) {
                    writeValue(dos, val);
                }
            }
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.BATCH_DATA, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode BATCH_DATA", e);
        }
    }

    private static ProtocolMessage.BatchDataResponse decodeBatchData(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        boolean hasMore = readByte(buf) != 0;
        int rowCount = readNonNegativeInt(buf, "numRows");
        List<List<WireValue>> rows = new ArrayList<>(rowCount);
        for (int r = 0; r < rowCount; r++) {
            List<WireValue> row = new ArrayList<>();
            // Note: callers know numCols from STREAM_OPENED; readValue per cell only works if
            // batch decoding knows numCols. Provide helper decodeBatchData(payload, numCols).
            rows.add(row);
        }
        throw new ProtocolException("Use ProtocolCodec.decodeBatchData(Frame, int numCols) to decode BATCH_DATA");
    }

    public static ProtocolMessage.BatchDataResponse decodeBatchData(Frame frame, int numCols) throws ProtocolException {
        if (frame.opCode() != OpCode.BATCH_DATA) {
            throw new ProtocolException("Expected BATCH_DATA frame");
        }
        if (numCols < 0) {
            throw new ProtocolException("numCols must be non-negative");
        }
        ByteBuffer buf = ByteBuffer.wrap(frame.payloadUnsafe());
        boolean hasMore = readByte(buf) != 0;
        int rowCount = readNonNegativeInt(buf, "numRows");
        List<List<WireValue>> rows = new ArrayList<>(rowCount);
        for (int r = 0; r < rowCount; r++) {
            List<WireValue> row = new ArrayList<>(numCols);
            for (int c = 0; c < numCols; c++) {
                row.add(readValue(buf));
            }
            rows.add(row);
        }
        ensureFullyConsumed(buf, "BATCH_DATA");
        return new ProtocolMessage.BatchDataResponse(hasMore, rows);
    }

    private static Frame encodeSessionSetScope(ProtocolMessage.SessionSetScopeRequest req) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(96);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, req.username());
            writeString(dos, req.role());
            writeString(dos, req.allowedTablesCsv());
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.SESSION_SET_SCOPE, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode SESSION_SET_SCOPE", e);
        }
    }

    private static ProtocolMessage.SessionSetScopeRequest decodeSessionSetScope(byte[] payload)
            throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String username = readString(buf);
        String role = readString(buf);
        String allowedTablesCsv = readString(buf);
        ensureFullyConsumed(buf, "SESSION_SET_SCOPE");
        return new ProtocolMessage.SessionSetScopeRequest(username, role, allowedTablesCsv);
    }

    private static Frame encodeScopeSet(ProtocolMessage.ScopeSetResponse resp) throws ProtocolException {
        try {
            ByteArrayOutputStream baos = new ByteArrayOutputStream(64);
            DataOutputStream dos = new DataOutputStream(baos);
            writeString(dos, resp.username());
            writeString(dos, resp.role());
            dos.flush();
            byte[] bytes = baos.toByteArray();
            checkPayloadSize(bytes.length);
            return new Frame(OpCode.SCOPE_SET, bytes);
        } catch (ProtocolException e) {
            throw e;
        } catch (IOException e) {
            throw new ProtocolException("Failed to encode SCOPE_SET", e);
        }
    }

    private static ProtocolMessage.ScopeSetResponse decodeScopeSet(byte[] payload) throws ProtocolException {
        ByteBuffer buf = ByteBuffer.wrap(payload);
        String username = readString(buf);
        String role = readString(buf);
        ensureFullyConsumed(buf, "SCOPE_SET");
        return new ProtocolMessage.ScopeSetResponse(username, role);
    }
}

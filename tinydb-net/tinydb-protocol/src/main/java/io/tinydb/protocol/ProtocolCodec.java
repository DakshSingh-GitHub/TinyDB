package io.tinydb.protocol;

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
            case ProtocolMessage.PongResponse _ -> new Frame(OpCode.PONG, EMPTY);
            case ProtocolMessage.ResultSetResponse rs -> encodeResultSet(rs);
            case ProtocolMessage.UpdateOkResponse upd -> encodeUpdateOk(upd);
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
}

package io.tinydb.server.pg;

import io.tinydb.nativebridge.CellValue;
import io.tinydb.protocol.ErrorCodes;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.List;

/**
 * Low-level binary framing and message encoders for PostgreSQL Wire Protocol v3.
 */
public final class PgWireCodec {

    public static final int SSL_REQUEST_CODE = 80877103;
    public static final int PROTOCOL_V3_CODE = 196608;

    private PgWireCodec() {
    }

    public static void writeMessage(OutputStream out, byte tag, byte[] body) throws IOException {
        int len = 4 + body.length;
        out.write(tag);
        out.write((len >>> 24) & 0xFF);
        out.write((len >>> 16) & 0xFF);
        out.write((len >>> 8) & 0xFF);
        out.write(len & 0xFF);
        if (body.length > 0) {
            out.write(body);
        }
    }

    public static void writeAuthOk(OutputStream out) throws IOException {
        writeMessage(out, (byte) 'R', new byte[]{0, 0, 0, 0});
    }

    public static void writeAuthCleartextPassword(OutputStream out) throws IOException {
        writeMessage(out, (byte) 'R', new byte[]{0, 0, 0, 3});
    }

    public static void writeParameterStatus(OutputStream out, String key, String value) throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream(64);
        writeCString(baos, key);
        writeCString(baos, value);
        writeMessage(out, (byte) 'S', baos.toByteArray());
    }

    public static void writeBackendKeyData(OutputStream out, int pid, int secret) throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream(8);
        DataOutputStream dos = new DataOutputStream(baos);
        dos.writeInt(pid);
        dos.writeInt(secret);
        writeMessage(out, (byte) 'K', baos.toByteArray());
    }

    public static void writeReadyForQuery(OutputStream out, byte txnStatus) throws IOException {
        writeMessage(out, (byte) 'Z', new byte[]{txnStatus});
        out.flush();
    }

    public static void writeEmptyQueryResponse(OutputStream out) throws IOException {
        writeMessage(out, (byte) 'I', new byte[0]);
    }

    public static void writeParseComplete(OutputStream out) throws IOException {
        writeMessage(out, (byte) '1', new byte[0]);
    }

    public static void writeBindComplete(OutputStream out) throws IOException {
        writeMessage(out, (byte) '2', new byte[0]);
    }

    public static void writeCloseComplete(OutputStream out) throws IOException {
        writeMessage(out, (byte) '3', new byte[0]);
    }

    public static void writeNoData(OutputStream out) throws IOException {
        writeMessage(out, (byte) 'n', new byte[0]);
    }

    public static void writeParameterDescription(OutputStream out, int[] oids) throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream(2 + oids.length * 4);
        DataOutputStream dos = new DataOutputStream(baos);
        dos.writeShort(oids.length);
        for (int oid : oids) {
            dos.writeInt(oid);
        }
        writeMessage(out, (byte) 't', baos.toByteArray());
    }

    public static void writeRowDescription(OutputStream out, List<String> columns, List<List<CellValue>> rows)
            throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream(128);
        DataOutputStream dos = new DataOutputStream(baos);
        dos.writeShort(columns.size());
        for (int c = 0; c < columns.size(); c++) {
            int oid = PgTypeOid.TEXT;
            for (List<CellValue> r : rows) {
                if (c < r.size() && r.get(c) != null && !(r.get(c) instanceof CellValue.NullVal)) {
                    oid = PgTypeOid.oidFor(r.get(c));
                    break;
                }
            }
            writeCString(baos, columns.get(c));
            dos.writeInt(0);                        // table OID
            dos.writeShort(0);                      // column attr num
            dos.writeInt(oid);                      // type OID
            dos.writeShort(PgTypeOid.typeSizeForOid(oid)); // type size
            dos.writeInt(-1);                       // type modifier
            dos.writeShort(0);                      // format code: 0 = text
        }
        writeMessage(out, (byte) 'T', baos.toByteArray());
    }

    public static void writeDataRow(OutputStream out, List<CellValue> row) throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream(128);
        DataOutputStream dos = new DataOutputStream(baos);
        dos.writeShort(row.size());
        for (CellValue cell : row) {
            byte[] bytes = PgTypeOid.toTextBytes(cell);
            if (bytes == null) {
                dos.writeInt(-1);
            } else {
                dos.writeInt(bytes.length);
                dos.write(bytes);
            }
        }
        writeMessage(out, (byte) 'D', baos.toByteArray());
    }

    public static void writeCommandComplete(OutputStream out, String tag) throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream(tag.length() + 1);
        writeCString(baos, tag);
        writeMessage(out, (byte) 'C', baos.toByteArray());
    }

    public static void writeErrorResponse(OutputStream out, int errorCode, String message) throws IOException {
        writeErrorResponse(out, sqlStateFor(errorCode), message);
    }

    public static void writeErrorResponse(OutputStream out, String sqlState, String message) throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream(64);
        baos.write('S');
        writeCString(baos, "ERROR");
        baos.write('V');
        writeCString(baos, "ERROR");
        baos.write('C');
        writeCString(baos, sqlState == null || sqlState.isBlank() ? "HY000" : sqlState);
        baos.write('M');
        writeCString(baos, message == null ? "TinyDB error" : message);
        baos.write(0);
        writeMessage(out, (byte) 'E', baos.toByteArray());
    }

    public static String sqlStateFor(int errorCode) {
        return switch (errorCode) {
            case ErrorCodes.IO_ERROR -> "08006";
            case ErrorCodes.CORRUPT_PAGE -> "XX001";
            case ErrorCodes.OUT_OF_MEMORY -> "53200";
            case ErrorCodes.KEY_NOT_FOUND -> "02000";
            case ErrorCodes.DUPLICATE_KEY -> "23505";
            case ErrorCodes.SYNTAX_ERROR -> "42601";
            case ErrorCodes.SEMANTIC_ERROR -> "42000";
            case ErrorCodes.CONSTRAINT_VIOLATION -> "23000";
            case ErrorCodes.TX_ABORTED -> "40000";
            case ErrorCodes.DEADLOCK -> "40P01";
            case ErrorCodes.SERIALIZATION_FAILURE -> "40001";
            case ErrorCodes.INVALID_ARGUMENT -> "22023";
            case ErrorCodes.PERMISSION_DENIED -> "42501";
            default -> "HY000";
        };
    }

    public static void writeCString(ByteArrayOutputStream baos, String value) {
        byte[] bytes = value.getBytes(StandardCharsets.UTF_8);
        baos.write(bytes, 0, bytes.length);
        baos.write(0);
    }

    public static String readCString(byte[] buf, int[] offset) {
        int start = offset[0];
        int pos = start;
        while (pos < buf.length && buf[pos] != 0) {
            pos++;
        }
        String s = new String(buf, start, pos - start, StandardCharsets.UTF_8);
        offset[0] = Math.min(pos + 1, buf.length);
        return s;
    }

    public static int readInt32(byte[] buf, int[] offset) {
        int i = offset[0];
        offset[0] = i + 4;
        return ((buf[i] & 0xFF) << 24)
                | ((buf[i + 1] & 0xFF) << 16)
                | ((buf[i + 2] & 0xFF) << 8)
                | (buf[i + 3] & 0xFF);
    }

    public static short readInt16(byte[] buf, int[] offset) {
        int i = offset[0];
        offset[0] = i + 2;
        return (short) (((buf[i] & 0xFF) << 8) | (buf[i + 1] & 0xFF));
    }
}

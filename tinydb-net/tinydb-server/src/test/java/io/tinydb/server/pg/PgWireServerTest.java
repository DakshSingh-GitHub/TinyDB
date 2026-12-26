package io.tinydb.server.pg;

import io.tinydb.server.ServerConfig;
import io.tinydb.server.TinyDBServer;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

class PgWireServerTest {

    @TempDir
    Path tempDir;

    private record PgMsg(char tag, byte[] body) {
    }

    private static PgMsg readMsg(DataInputStream in) throws IOException {
        char tag = (char) in.readUnsignedByte();
        int len = in.readInt();
        byte[] body = (len > 4) ? in.readNBytes(len - 4) : new byte[0];
        return new PgMsg(tag, body);
    }

    private static void writeMsg(DataOutputStream out, char tag, byte[] body) throws IOException {
        out.writeByte(tag);
        out.writeInt(4 + body.length);
        out.write(body);
        out.flush();
    }

    private static void writeCString(ByteArrayOutputStream baos, String s) {
        byte[] b = s.getBytes(StandardCharsets.UTF_8);
        baos.write(b, 0, b.length);
        baos.write(0);
    }

    @Test
    void startupSimpleQueryExtendedQueryTransactionsAndTerminate() throws Exception {
        Path dbPath = tempDir.resolve("pg_wire.db");
        try (TinyDBServer backend = TinyDBServer.open(dbPath, ServerConfig.onPort(0));
             PgWireServer pg = new PgWireServer(backend, "127.0.0.1", 0, 16, 15_000)) {
            backend.start();
            pg.start();

            try (Socket socket = new Socket("127.0.0.1", pg.port())) {
                socket.setSoTimeout(10_000);
                DataInputStream in = new DataInputStream(new BufferedInputStream(socket.getInputStream()));
                DataOutputStream out = new DataOutputStream(new BufferedOutputStream(socket.getOutputStream()));

                // 1. SSLRequest -> 'N'
                out.writeInt(8);
                out.writeInt(PgWireCodec.SSL_REQUEST_CODE);
                out.flush();
                assertEquals('N', (char) in.readUnsignedByte());

                // 2. Startup v3.0
                ByteArrayOutputStream startup = new ByteArrayOutputStream();
                writeCString(startup, "user");
                writeCString(startup, "postgres");
                writeCString(startup, "database");
                writeCString(startup, "default");
                startup.write(0);
                byte[] sb = startup.toByteArray();
                out.writeInt(8 + sb.length);
                out.writeInt(PgWireCodec.PROTOCOL_V3_CODE);
                out.write(sb);
                out.flush();

                // Read until ReadyForQuery ('Z')
                boolean sawAuthOk = false;
                boolean sawVersion = false;
                while (true) {
                    PgMsg m = readMsg(in);
                    if (m.tag() == 'R') {
                        sawAuthOk = true;
                    } else if (m.tag() == 'S') {
                        String s = new String(m.body(), StandardCharsets.UTF_8);
                        if (s.contains("server_version")) {
                            sawVersion = true;
                        }
                    } else if (m.tag() == 'Z') {
                        assertEquals('I', (char) m.body()[0]);
                        break;
                    }
                }
                assertTrue(sawAuthOk);
                assertTrue(sawVersion);

                // 3. psql startup probes (SET client_encoding & SELECT version())
                sendSimpleQuery(out, "SET client_encoding TO 'UTF8'");
                assertEquals('C', readMsg(in).tag());
                assertEquals('Z', readMsg(in).tag());

                sendSimpleQuery(out, "SELECT version()");
                assertEquals('T', readMsg(in).tag());
                PgMsg verRow = readMsg(in);
                assertEquals('D', verRow.tag());
                assertTrue(new String(verRow.body(), StandardCharsets.UTF_8).contains("TinyDB"));
                assertEquals('C', readMsg(in).tag());
                assertEquals('Z', readMsg(in).tag());

                // 4. Simple Query: CREATE TABLE, BEGIN, INSERT, COMMIT
                sendSimpleQuery(out, "CREATE TABLE pg_items (id INT PRIMARY KEY, name VARCHAR, ok BOOL)");
                assertEquals('C', readMsg(in).tag());
                assertEquals('Z', readMsg(in).tag());

                sendSimpleQuery(out, "BEGIN");
                assertEquals('C', readMsg(in).tag());
                assertEquals('T', (char) readMsg(in).body()[0]); // inside txn

                sendSimpleQuery(out, "INSERT INTO pg_items VALUES (1, 'alpha', TRUE)");
                assertEquals('C', readMsg(in).tag());
                assertEquals('T', (char) readMsg(in).body()[0]);

                sendSimpleQuery(out, "COMMIT");
                assertEquals('C', readMsg(in).tag());
                assertEquals('I', (char) readMsg(in).body()[0]);

                // 5. Extended Query: Parse -> Describe -> Bind -> Execute -> Close -> Sync
                ByteArrayOutputStream parse = new ByteArrayOutputStream();
                writeCString(parse, "s1");
                writeCString(parse, "INSERT INTO pg_items VALUES ($1, $2, $3)");
                DataOutputStream pdos = new DataOutputStream(parse);
                pdos.writeShort(3);
                pdos.writeInt(PgTypeOid.INT8);
                pdos.writeInt(PgTypeOid.TEXT);
                pdos.writeInt(PgTypeOid.BOOL);
                writeMsg(out, 'P', parse.toByteArray());

                ByteArrayOutputStream desc = new ByteArrayOutputStream();
                desc.write('S');
                writeCString(desc, "s1");
                writeMsg(out, 'D', desc.toByteArray());

                ByteArrayOutputStream bind = new ByteArrayOutputStream();
                writeCString(bind, "p1");
                writeCString(bind, "s1");
                DataOutputStream bdos = new DataOutputStream(bind);
                bdos.writeShort(0); // all text format
                bdos.writeShort(3); // 3 params
                byte[] p1 = "2".getBytes(StandardCharsets.UTF_8);
                bdos.writeInt(p1.length);
                bdos.write(p1);
                byte[] p2 = "beta".getBytes(StandardCharsets.UTF_8);
                bdos.writeInt(p2.length);
                bdos.write(p2);
                byte[] p3 = "f".getBytes(StandardCharsets.UTF_8);
                bdos.writeInt(p3.length);
                bdos.write(p3);
                bdos.writeShort(0); // default text results
                writeMsg(out, 'B', bind.toByteArray());

                ByteArrayOutputStream exec = new ByteArrayOutputStream();
                writeCString(exec, "p1");
                new DataOutputStream(exec).writeInt(0);
                writeMsg(out, 'E', exec.toByteArray());

                ByteArrayOutputStream close = new ByteArrayOutputStream();
                close.write('S');
                writeCString(close, "s1");
                writeMsg(out, 'C', close.toByteArray());

                writeMsg(out, 'S', new byte[0]);

                List<Character> tags = new ArrayList<>();
                while (true) {
                    PgMsg m = readMsg(in);
                    tags.add(m.tag());
                    if (m.tag() == 'Z') break;
                }
                assertEquals(List.of('1', 't', 'n', '2', 'C', '3', 'Z'), tags);

                // Verify both rows via Simple Query SELECT
                sendSimpleQuery(out, "SELECT id, name, ok FROM pg_items ORDER BY id ASC");
                assertEquals('T', readMsg(in).tag());
                assertEquals('D', readMsg(in).tag());
                assertEquals('D', readMsg(in).tag());
                PgMsg done = readMsg(in);
                assertEquals('C', done.tag());
                assertTrue(new String(done.body(), StandardCharsets.UTF_8).startsWith("SELECT 2"));
                assertEquals('Z', readMsg(in).tag());

                // 6. Extended Query error skips messages until Sync ('S')
                ByteArrayOutputStream badParse = new ByteArrayOutputStream();
                writeCString(badParse, "bad");
                writeCString(badParse, "NOT VALID SQL");
                new DataOutputStream(badParse).writeShort(0);
                writeMsg(out, 'P', badParse.toByteArray());
                writeMsg(out, 'E', new byte[]{0, 0, 0, 0, 0}); // skipped due to error state
                writeMsg(out, 'S', new byte[0]);
                assertEquals('E', readMsg(in).tag());
                assertEquals('Z', readMsg(in).tag());

                // 7. Terminate ('X')
                writeMsg(out, 'X', new byte[0]);
            }
        }
    }

    private static void sendSimpleQuery(DataOutputStream out, String sql) throws IOException {
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        writeCString(baos, sql);
        writeMsg(out, 'Q', baos.toByteArray());
    }
}

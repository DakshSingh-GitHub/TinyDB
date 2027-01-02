package io.tdb.server;

import io.tdb.protocol.Frame;
import io.tdb.protocol.FrameCodec;
import io.tdb.protocol.OpCode;
import io.tdb.protocol.ProtocolCodec;
import io.tdb.protocol.ProtocolMessage;
import io.tdb.protocol.WireValue;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.Socket;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertTrue;

@SuppressWarnings("unused")
class TdbServerTest {

    @TempDir
    Path tempDir;

    @Test
    void sixtyFourConcurrentVirtualThreadClientsMixedWorkload() throws Exception {
        Path dbPath = tempDir.resolve("concurrent.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 128, 15_000, 15_000L);

        try (TdbServer server = TdbServer.open(dbPath, cfg)) {
            server.start();
            int port = server.port();
            assertTrue(port > 0);

            try (RawClient setup = new RawClient("127.0.0.1", port)) {
                assertInstanceOf(ProtocolMessage.PongResponse.class,
                        setup.send(ProtocolMessage.PingRequest.INSTANCE));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        setup.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE events (id INT PRIMARY KEY, worker VARCHAR)")));
            }

            final int clientCount = 64;
            CountDownLatch ready = new CountDownLatch(clientCount);
            CountDownLatch go = new CountDownLatch(1);
            List<Future<?>> futures = new ArrayList<>(clientCount);

            try (ExecutorService pool = Executors.newVirtualThreadPerTaskExecutor()) {
                for (int i = 1; i <= clientCount; i++) {
                    final int id = i;
                    futures.add(pool.submit(() -> {
                        try (RawClient client = new RawClient("127.0.0.1", port)) {
                            ready.countDown();
                            assertTrue(go.await(10, TimeUnit.SECONDS));

                            // PING
                            assertInstanceOf(ProtocolMessage.PongResponse.class,
                                    client.send(ProtocolMessage.PingRequest.INSTANCE));

                            // INSERT
                            ProtocolMessage.Response ins = client.send(new ProtocolMessage.QueryRequest(
                                    "INSERT INTO events VALUES (" + id + ", 'worker-" + id + "')"));
                            ProtocolMessage.UpdateOkResponse ok =
                                    assertInstanceOf(ProtocolMessage.UpdateOkResponse.class, ins);
                            assertEquals(1L, ok.affectedRows());

                            // SELECT own row
                            ProtocolMessage.Response sel = client.send(new ProtocolMessage.QueryRequest(
                                    "SELECT id, worker FROM events WHERE id = " + id));
                            ProtocolMessage.ResultSetResponse rs =
                                    assertInstanceOf(ProtocolMessage.ResultSetResponse.class, sel);
                            assertEquals(1, rs.rows().size());
                            assertEquals(new WireValue.IntValue(id), rs.rows().get(0).get(0));
                            assertEquals(new WireValue.StringValue("worker-" + id), rs.rows().get(0).get(1));
                        }
                        return null;
                    }));
                }

                assertTrue(ready.await(10, TimeUnit.SECONDS));
                go.countDown();

                for (Future<?> f : futures) {
                    f.get(30, TimeUnit.SECONDS);
                }
            }

            try (RawClient verify = new RawClient("127.0.0.1", port)) {
                ProtocolMessage.ResultSetResponse rs = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        verify.send(new ProtocolMessage.QueryRequest("SELECT id FROM events")));
                assertEquals(clientCount, rs.rows().size());
            }
        }
    }

    @Test
    void concurrentSessionsObserveMvccSnapshotIsolationWithoutBlocking() throws Exception {
        Path dbPath = tempDir.resolve("isolation.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 32, 15_000, 15_000L);

        try (TdbServer server = TdbServer.open(dbPath, cfg)) {
            server.start();
            int port = server.port();

            try (RawClient sessionA = new RawClient("127.0.0.1", port);
                 RawClient sessionB = new RawClient("127.0.0.1", port)) {

                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE ledger (id INT PRIMARY KEY, note VARCHAR)")));

                // Session A starts an explicit transaction and inserts a row without committing.
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("BEGIN;")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO ledger VALUES (100, 'from_session_a')")));

                // Session B concurrently executes SELECT and INSERT without blocking on Session A.
                ProtocolMessage.ResultSetResponse bSel = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        sessionB.send(new ProtocolMessage.QueryRequest("SELECT id, note FROM ledger ORDER BY id ASC")));
                assertTrue(bSel.rows().isEmpty(), "Session B must not see Session A's uncommitted row");

                ProtocolMessage.UpdateOkResponse bIns = assertInstanceOf(
                        ProtocolMessage.UpdateOkResponse.class,
                        sessionB.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO ledger VALUES (200, 'from_session_b')")));
                assertEquals(1L, bIns.affectedRows());

                // Session A commits; both rows are now visible.
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("COMMIT;")));

                ProtocolMessage.ResultSetResponse all = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        sessionB.send(new ProtocolMessage.QueryRequest("SELECT id FROM ledger ORDER BY id ASC")));
                assertEquals(2, all.rows().size());
                assertEquals(new WireValue.IntValue(100L), all.rows().get(0).get(0));
                assertEquals(new WireValue.IntValue(200L), all.rows().get(1).get(0));
            }
        }
    }

    @Test
    void abruptDisconnectRollsBackUncommittedTransaction() throws Exception {
        Path dbPath = tempDir.resolve("abrupt_disconnect.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 32, 15_000, 15_000L);

        try (TdbServer server = TdbServer.open(dbPath, cfg)) {
            server.start();
            int port = server.port();

            try (RawClient sessionA = new RawClient("127.0.0.1", port);
                 RawClient sessionB = new RawClient("127.0.0.1", port)) {
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE orders (id INT PRIMARY KEY, item VARCHAR)")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO orders VALUES (1, 'committed_item')")));

                // Session A starts a transaction and writes an uncommitted row.
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("BEGIN;")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO orders VALUES (999, 'uncommitted_item')")));

                // Force-drop Session A's TCP socket without ROLLBACK or CLOSE.
                sessionA.abortRawSocket();

                // Poll briefly until Session A's handler closes its TdbSession and rolls back row 999.
                Thread.sleep(100);

                ProtocolMessage.ResultSetResponse rs = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        sessionB.send(new ProtocolMessage.QueryRequest("SELECT id, item FROM orders ORDER BY id ASC")));
                assertEquals(1, rs.rows().size());
                assertEquals(new WireValue.IntValue(1L), rs.rows().get(0).get(0));
                assertEquals(new WireValue.StringValue("committed_item"), rs.rows().get(0).get(1));
            }
        }
    }

    @Test
    void adversarialFrameReturnsErrorAndClosesWithoutCrashingServer() throws Exception {
        Path dbPath = tempDir.resolve("adversarial.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 16, 5_000, 5_000L);

        try (TdbServer server = TdbServer.open(dbPath, cfg)) {
            server.start();
            int port = server.port();

            try (Socket bad = new Socket("127.0.0.1", port)) {
                bad.setSoTimeout(3_000);
                OutputStream out = bad.getOutputStream();
                // Invalid magic byte + oversized payload length
                out.write(new byte[]{0x7F, FrameCodec.VERSION, OpCode.QUERY, 0x7F, (byte) 0xFF, (byte) 0xFF, (byte) 0xFF});
                out.flush();

                Frame errFrame = FrameCodec.readFrame(bad.getInputStream());
                ProtocolMessage.ErrorResponse err =
                        assertInstanceOf(ProtocolMessage.ErrorResponse.class, ProtocolCodec.decodeResponse(errFrame));
                assertTrue(err.message().contains("magic"));
            }

            // Server stays completely healthy for subsequent clients.
            try (RawClient good = new RawClient("127.0.0.1", port)) {
                assertInstanceOf(ProtocolMessage.PongResponse.class,
                        good.send(ProtocolMessage.PingRequest.INSTANCE));
            }
        }
    }

    @Test
    void concurrentSerializableSessionsDetectWriteSkewConflict() throws Exception {
        Path dbPath = tempDir.resolve("serializable_conflict.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 16, 10_000, 10_000L);

        try (TdbServer server = TdbServer.open(dbPath, cfg)) {
            server.start();
            int port = server.port();

            try (RawClient sessionA = new RawClient("127.0.0.1", port);
                 RawClient sessionB = new RawClient("127.0.0.1", port)) {

                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE acct (id INT PRIMARY KEY, bal INT)")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO acct VALUES (1, 100)")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO acct VALUES (2, 100)")));

                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "BEGIN ISOLATION LEVEL SERIALIZABLE;")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionB.send(new ProtocolMessage.QueryRequest(
                                "BEGIN ISOLATION LEVEL SERIALIZABLE;")));

                assertInstanceOf(ProtocolMessage.ResultSetResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("SELECT bal FROM acct WHERE id = 2")));
                assertInstanceOf(ProtocolMessage.ResultSetResponse.class,
                        sessionB.send(new ProtocolMessage.QueryRequest("SELECT bal FROM acct WHERE id = 1")));

                ProtocolMessage.Response aUpdate =
                        sessionA.send(new ProtocolMessage.QueryRequest("UPDATE acct SET bal = 50 WHERE id = 1"));
                ProtocolMessage.Response bUpdate =
                        sessionB.send(new ProtocolMessage.QueryRequest("UPDATE acct SET bal = 50 WHERE id = 2"));

                boolean ssiTriggered = false;
                if (aUpdate instanceof ProtocolMessage.ErrorResponse aErr) {
                    assertEquals(io.tdb.protocol.ErrorCodes.SERIALIZATION_FAILURE, aErr.errorCode());
                    ssiTriggered = true;
                } else {
                    ProtocolMessage.Response aCommit =
                            sessionA.send(new ProtocolMessage.QueryRequest("COMMIT;"));
                    if (aCommit instanceof ProtocolMessage.ErrorResponse aErr) {
                        assertEquals(io.tdb.protocol.ErrorCodes.SERIALIZATION_FAILURE, aErr.errorCode());
                        ssiTriggered = true;
                    }
                }

                if (bUpdate instanceof ProtocolMessage.ErrorResponse bErr) {
                    assertEquals(io.tdb.protocol.ErrorCodes.SERIALIZATION_FAILURE, bErr.errorCode());
                    ssiTriggered = true;
                } else {
                    ProtocolMessage.Response bCommit =
                            sessionB.send(new ProtocolMessage.QueryRequest("COMMIT;"));
                    if (bCommit instanceof ProtocolMessage.ErrorResponse bErr) {
                        assertEquals(io.tdb.protocol.ErrorCodes.SERIALIZATION_FAILURE, bErr.errorCode());
                        ssiTriggered = true;
                    }
                }
                assertTrue(ssiTriggered, "Expected SSI SERIALIZATION_FAILURE on write skew");
            }
        }
    }

    @Test
    void connectionCapRejectsExcessClientsAndGracefulShutdownPersistsCommittedData() throws Exception {
        Path dbPath = tempDir.resolve("cap_and_shutdown.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 2, 10_000, 10_000L);

        TdbServer server = TdbServer.open(dbPath, cfg);
        try {
            server.start();
            int port = server.port();

            try (RawClient c1 = new RawClient("127.0.0.1", port);
                 RawClient c2 = new RawClient("127.0.0.1", port)) {

                assertInstanceOf(ProtocolMessage.PongResponse.class,
                        c1.send(ProtocolMessage.PingRequest.INSTANCE));
                assertInstanceOf(ProtocolMessage.PongResponse.class,
                        c2.send(ProtocolMessage.PingRequest.INSTANCE));

                // 3rd concurrent client exceeds maxConnections = 2 and receives ERROR frame.
                try (Socket c3 = new Socket("127.0.0.1", port)) {
                    c3.setSoTimeout(3_000);
                    Frame errFrame = FrameCodec.readFrame(c3.getInputStream());
                    ProtocolMessage.ErrorResponse err = assertInstanceOf(
                            ProtocolMessage.ErrorResponse.class, ProtocolCodec.decodeResponse(errFrame));
                    assertTrue(err.message().contains("Maximum concurrent connections"));
                }

                // Commit one row and leave a second row uncommitted at server shutdown.
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        c1.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE durable (id INT PRIMARY KEY)")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        c1.send(new ProtocolMessage.QueryRequest("INSERT INTO durable VALUES (1)")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        c2.send(new ProtocolMessage.QueryRequest("BEGIN;")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        c2.send(new ProtocolMessage.QueryRequest("INSERT INTO durable VALUES (2)")));

                // Close server while c2 still holds an open uncommitted transaction.
                server.close();
            }
        } finally {
            server.close();
        }

        // Reopen server on same DB and confirm row 1 persisted while row 2 was rolled back.
        try (TdbServer reopened = TdbServer.open(dbPath, ServerConfig.onPort(0))) {
            reopened.start();
            try (RawClient verify = new RawClient("127.0.0.1", reopened.port())) {
                ProtocolMessage.ResultSetResponse rs = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        verify.send(new ProtocolMessage.QueryRequest("SELECT id FROM durable")));
                assertEquals(1, rs.rows().size());
                assertEquals(new WireValue.IntValue(1L), rs.rows().get(0).get(0));
            }
        }
    }

    @Test
    void extendedWorkbenchProtocolAuthFolderTempDbSaveAsAndSchemaInfo() throws Exception {
        Path authDir = tempDir.resolve("auth_home");
        String prevProp = System.getProperty("tdb.auth.dir");
        System.setProperty("tdb.auth.dir", authDir.toString());
        try {
            Path dbDir = tempDir.resolve("dbs");
            java.nio.file.Files.createDirectories(dbDir);
            Path initialDb = dbDir.resolve("initial.db");

            try (TdbServer server = TdbServer.open(initialDb, ServerConfig.onPort(0))) {
                server.start();
                try (RawClient client = new RawClient("127.0.0.1", server.port())) {
                    // 1. First-login AUTH initializes master.auth
                    ProtocolMessage.AuthOkResponse authOk = assertInstanceOf(
                            ProtocolMessage.AuthOkResponse.class,
                            client.send(new ProtocolMessage.AuthRequest("tdb", "my-pass-123")));
                    assertEquals("parent_superuser", authOk.role());

                    // Wrong password rejected
                    ProtocolMessage.ErrorResponse badAuth = assertInstanceOf(
                            ProtocolMessage.ErrorResponse.class,
                            client.send(new ProtocolMessage.AuthRequest("tdb", "wrong-pass")));
                    assertEquals(io.tdb.protocol.ErrorCodes.PERMISSION_DENIED, badAuth.errorCode());

                    // Correct password accepted on subsequent login
                    ProtocolMessage.AuthOkResponse authOk2 = assertInstanceOf(
                            ProtocolMessage.AuthOkResponse.class,
                            client.send(new ProtocolMessage.AuthRequest("tdb", "my-pass-123")));
                    assertEquals("parent_superuser", authOk2.role());

                    // 2. LIST_FOLDER lists initial.db
                    ProtocolMessage.FolderListResponse fl = assertInstanceOf(
                            ProtocolMessage.FolderListResponse.class,
                            client.send(new ProtocolMessage.ListFolderRequest(dbDir.toString())));
                    assertTrue(fl.files().stream().anyMatch(f -> f.name().equals("initial.db")));

                    // 3. OPEN_DB with empty path + createIfMissing creates temp DB
                    ProtocolMessage.DbOpenedResponse tempOpened = assertInstanceOf(
                            ProtocolMessage.DbOpenedResponse.class,
                            client.send(new ProtocolMessage.OpenDbRequest("", true)));
                    assertTrue(tempOpened.isTemporary());
                    assertTrue(tempOpened.activePath().contains("untitled_"));

                    // Create table + index in temp DB
                    assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                            client.send(new ProtocolMessage.QueryRequest(
                                    "CREATE TABLE items (id INT PRIMARY KEY, name VARCHAR, price DOUBLE)")));
                    assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                            client.send(new ProtocolMessage.QueryRequest(
                                    "CREATE INDEX idx_items_name ON items (name)")));
                    assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                            client.send(new ProtocolMessage.QueryRequest(
                                    "INSERT INTO items VALUES (1, 'Bolt', 4.5)")));

                    // 4. SCHEMA_INFO inspects tables & indexes
                    ProtocolMessage.SchemaInfoResponse schema = assertInstanceOf(
                            ProtocolMessage.SchemaInfoResponse.class,
                            client.send(ProtocolMessage.SchemaInfoRequest.INSTANCE));
                    assertTrue(schema.isTemporary());
                    assertEquals(1, schema.tables().size());
                    assertEquals("items", schema.tables().get(0).name());
                    assertEquals(3, schema.tables().get(0).columns().size());
                    assertTrue(schema.tables().get(0).columns().get(0).primaryKey());
                    assertTrue(schema.indexes().stream().anyMatch(i -> i.name().equals("idx_items_name")));

                    // 5. SAVE_AS moves temp DB to permanent path and keeps data
                    Path savedPath = dbDir.resolve("saved_work.db");
                    ProtocolMessage.DbOpenedResponse saved = assertInstanceOf(
                            ProtocolMessage.DbOpenedResponse.class,
                            client.send(new ProtocolMessage.SaveAsRequest(savedPath.toString())));
                    assertFalse(saved.isTemporary());
                    assertEquals(savedPath.toAbsolutePath().normalize().toString(), saved.activePath());
                    assertTrue(java.nio.file.Files.exists(savedPath));

                    ProtocolMessage.ResultSetResponse rs = assertInstanceOf(
                            ProtocolMessage.ResultSetResponse.class,
                            client.send(new ProtocolMessage.QueryRequest("SELECT id, name FROM items")));
                    assertEquals(1, rs.rows().size());
                    assertEquals(new WireValue.StringValue("Bolt"), rs.rows().get(0).get(1));
                }
            }
        } finally {
            if (prevProp == null) {
                System.clearProperty("tdb.auth.dir");
            } else {
                System.setProperty("tdb.auth.dir", prevProp);
            }
        }
    }

    @Test
    void concurrentClientsOperateOnDifferentDatabasesSimultaneously() throws Exception {
        Path dbDefault = tempDir.resolve("default.db");
        Path dbAlpha = tempDir.resolve("alpha.db");
        Path dbBeta = tempDir.resolve("beta.db");

        try (TdbServer server = TdbServer.open(dbDefault, ServerConfig.onPort(0))) {
            server.start();
            int port = server.port();

            try (RawClient clientA = new RawClient("127.0.0.1", port);
                 RawClient clientB = new RawClient("127.0.0.1", port)) {

                // Client A opens alpha.db and begins an explicit transaction.
                ProtocolMessage.DbOpenedResponse openA = assertInstanceOf(
                        ProtocolMessage.DbOpenedResponse.class,
                        clientA.send(new ProtocolMessage.OpenDbRequest(dbAlpha.toString(), true)));
                assertEquals(dbAlpha.toAbsolutePath().normalize().toString(), openA.activePath());
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        clientA.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE alpha_tbl (id INT PRIMARY KEY, label VARCHAR)")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        clientA.send(new ProtocolMessage.QueryRequest("BEGIN;")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        clientA.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO alpha_tbl VALUES (1, 'from-alpha')")));

                // Client B concurrently opens beta.db — must NOT close Client A's session or roll back A's txn!
                ProtocolMessage.DbOpenedResponse openB = assertInstanceOf(
                        ProtocolMessage.DbOpenedResponse.class,
                        clientB.send(new ProtocolMessage.OpenDbRequest(dbBeta.toString(), true)));
                assertEquals(dbBeta.toAbsolutePath().normalize().toString(), openB.activePath());
                assertTrue(server.openDatabaseCount() >= 3);

                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        clientB.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE beta_tbl (id INT PRIMARY KEY, score INT)")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        clientB.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO beta_tbl VALUES (10, 999)")));

                // Client A commits its still-open transaction on alpha.db and verifies its schema & data.
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        clientA.send(new ProtocolMessage.QueryRequest("COMMIT;")));

                ProtocolMessage.SchemaInfoResponse schemaA = assertInstanceOf(
                        ProtocolMessage.SchemaInfoResponse.class,
                        clientA.send(ProtocolMessage.SchemaInfoRequest.INSTANCE));
                assertEquals(1, schemaA.tables().size());
                assertEquals("alpha_tbl", schemaA.tables().get(0).name());

                ProtocolMessage.ResultSetResponse rsA = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        clientA.send(new ProtocolMessage.QueryRequest("SELECT id, label FROM alpha_tbl")));
                assertEquals(1, rsA.rows().size());
                assertEquals(new WireValue.StringValue("from-alpha"), rsA.rows().get(0).get(1));

                // Client B verifies its own independent schema & data on beta.db.
                ProtocolMessage.SchemaInfoResponse schemaB = assertInstanceOf(
                        ProtocolMessage.SchemaInfoResponse.class,
                        clientB.send(ProtocolMessage.SchemaInfoRequest.INSTANCE));
                assertEquals(1, schemaB.tables().size());
                assertEquals("beta_tbl", schemaB.tables().get(0).name());

                ProtocolMessage.ResultSetResponse rsB = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        clientB.send(new ProtocolMessage.QueryRequest("SELECT id, score FROM beta_tbl")));
                assertEquals(1, rsB.rows().size());
                assertEquals(new WireValue.IntValue(999L), rsB.rows().get(0).get(1));
            }
        }
    }

    @Test
    void phase3PreparedStatementsAndExtendedDataTypesOverWire() throws Exception {
        Path dbPath = tempDir.resolve("phase3_wire.db");
        try (TdbServer server = TdbServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            try (RawClient client = new RawClient("127.0.0.1", server.port())) {
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE docs ("
                                        + "id INT PRIMARY KEY, "
                                        + "raw BLOB, "
                                        + "ts TIMESTAMP, "
                                        + "dt DATE, "
                                        + "meta JSON)")));

                ProtocolMessage.StmtPreparedResponse prepIns = assertInstanceOf(
                        ProtocolMessage.StmtPreparedResponse.class,
                        client.send(new ProtocolMessage.PrepareStmtRequest(
                                "INSERT INTO docs VALUES (?, ?, ?, ?, ?)")));
                assertEquals(5, prepIns.paramCount());

                byte[] blobBytes = new byte[]{(byte) 0xDE, (byte) 0xAD, (byte) 0xBE, (byte) 0xEF};
                long micros = 1_778_855_400_123_456L;
                int epochDays = 20_588;
                String json = "{\"ok\":true,\"n\":42}";

                ProtocolMessage.UpdateOkResponse insOk = assertInstanceOf(
                        ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.ExecPreparedRequest(
                                prepIns.stmtId(),
                                List.of(
                                        new WireValue.IntValue(1L),
                                        new WireValue.BlobValue(blobBytes),
                                        new WireValue.TimestampValue(micros),
                                        new WireValue.DateValue(epochDays),
                                        new WireValue.JsonValue(json)))));
                assertEquals(1L, insOk.affectedRows());

                ProtocolMessage.StmtPreparedResponse prepSel = assertInstanceOf(
                        ProtocolMessage.StmtPreparedResponse.class,
                        client.send(new ProtocolMessage.PrepareStmtRequest(
                                "SELECT id, raw, ts, dt, meta FROM docs WHERE id = $1")));
                assertEquals(1, prepSel.paramCount());

                ProtocolMessage.ResultSetResponse rs = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        client.send(new ProtocolMessage.ExecPreparedRequest(
                                prepSel.stmtId(), List.of(new WireValue.IntValue(1L)))));
                assertEquals(1, rs.rows().size());
                assertEquals(new WireValue.IntValue(1L), rs.rows().get(0).get(0));
                assertEquals(new WireValue.BlobValue(blobBytes), rs.rows().get(0).get(1));
                assertEquals(new WireValue.TimestampValue(micros), rs.rows().get(0).get(2));
                assertEquals(new WireValue.DateValue(epochDays), rs.rows().get(0).get(3));
                assertEquals(new WireValue.JsonValue(json), rs.rows().get(0).get(4));

                assertInstanceOf(ProtocolMessage.StmtClosedResponse.class,
                        client.send(new ProtocolMessage.CloseStmtRequest(prepIns.stmtId())));
                assertInstanceOf(ProtocolMessage.StmtClosedResponse.class,
                        client.send(new ProtocolMessage.CloseStmtRequest(prepSel.stmtId())));
            }
        }
    }

    @Test
    void streamingCursorTransfersOver20MiBResultSet() throws Exception {
        Path dbPath = tempDir.resolve("stream_20mb.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 16, 30_000, 30_000L);

        try (TdbServer server = TdbServer.open(dbPath, cfg)) {
            server.start();
            int port = server.port();

            try (RawClient client = new RawClient("127.0.0.1", port)) {
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE big_stream (id INT PRIMARY KEY, payload VARCHAR)")));

                String chunk = "A".repeat(100_000); // 100 KB per row
                int totalRows = 220; // ~22 MiB total (> 16 MiB single frame limit)
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.QueryRequest("BEGIN;")));
                ProtocolMessage.StmtPreparedResponse prep = assertInstanceOf(
                        ProtocolMessage.StmtPreparedResponse.class,
                        client.send(new ProtocolMessage.PrepareStmtRequest(
                                "INSERT INTO big_stream VALUES (?, ?)")));
                for (int i = 1; i <= totalRows; i++) {
                    assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                            client.send(new ProtocolMessage.ExecPreparedRequest(
                                    prep.stmtId(),
                                    List.of(new WireValue.IntValue(i), new WireValue.StringValue(chunk)))));
                }
                assertInstanceOf(ProtocolMessage.StmtClosedResponse.class,
                        client.send(new ProtocolMessage.CloseStmtRequest(prep.stmtId())));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.QueryRequest("COMMIT;")));

                // Stream via QUERY_STREAM + FETCH_BATCH
                FrameCodec.writeFrame(client.out, ProtocolCodec.encode(
                        new ProtocolMessage.QueryStreamRequest(
                                "SELECT id, payload FROM big_stream ORDER BY id ASC", 1000)));
                Frame openFrame = FrameCodec.readFrame(client.in);
                ProtocolMessage.StreamOpenedResponse opened = assertInstanceOf(
                        ProtocolMessage.StreamOpenedResponse.class,
                        ProtocolCodec.decodeResponse(openFrame));
                assertEquals(2, opened.columns().size());
                assertTrue(opened.hasMore(), "Expected >20 MiB result to span multiple frames");

                int received = opened.rows().size();
                int batches = 1;
                boolean hasMore = opened.hasMore();
                while (hasMore) {
                    FrameCodec.writeFrame(client.out, ProtocolCodec.encode(
                            new ProtocolMessage.FetchBatchRequest(opened.cursorId(), 1000)));
                    Frame batchFrame = FrameCodec.readFrame(client.in);
                    ProtocolMessage.BatchDataResponse batch =
                            ProtocolCodec.decodeBatchData(batchFrame, opened.columns().size());
                    received += batch.rows().size();
                    hasMore = batch.hasMore();
                    batches++;
                }
                assertEquals(totalRows, received);
                assertTrue(batches >= 5, "Expected server 4 MiB cap to split into >=5 batches, got " + batches);
            }
        }
    }

    @Test
    void phase10SessionSetScopeEnforcesRoleAndAllowedTables() throws Exception {
        Path dbPath = tempDir.resolve("scope_test.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 16, 30_000, 30_000L);
        try (TdbServer server = TdbServer.open(dbPath, cfg)) {
            server.start();
            try (RawClient client = new RawClient("127.0.0.1", server.port())) {
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE pub_t (id INT PRIMARY KEY, v VARCHAR);")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO pub_t VALUES (1, 'ok');")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE priv_t (id INT PRIMARY KEY, s VARCHAR);")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        client.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO priv_t VALUES (1, 'secret');")));

                ProtocolMessage.Response scopeResp = client.send(
                        new ProtocolMessage.SessionSetScopeRequest("pat:t1", "viewer", "pub_t"));
                assertInstanceOf(ProtocolMessage.ScopeSetResponse.class, scopeResp);

                // Allowed SELECT succeeds
                ProtocolMessage.Response okRes = client.send(
                        new ProtocolMessage.QueryRequest("SELECT * FROM pub_t;"));
                assertInstanceOf(ProtocolMessage.ResultSetResponse.class, okRes);
                assertEquals(1, ((ProtocolMessage.ResultSetResponse) okRes).rows().size());

                // Disallowed table SELECT rejected with PERMISSION_DENIED
                ProtocolMessage.Response deniedTable = client.send(
                        new ProtocolMessage.QueryRequest("SELECT * FROM priv_t;"));
                assertInstanceOf(ProtocolMessage.ErrorResponse.class, deniedTable);
                assertEquals(io.tdb.protocol.ErrorCodes.PERMISSION_DENIED,
                        ((ProtocolMessage.ErrorResponse) deniedTable).errorCode());

                // Subquery referencing disallowed table rejected
                ProtocolMessage.Response deniedSub = client.send(
                        new ProtocolMessage.QueryRequest(
                                "SELECT id FROM pub_t WHERE id IN (SELECT id FROM priv_t);"));
                assertInstanceOf(ProtocolMessage.ErrorResponse.class, deniedSub);
                assertEquals(io.tdb.protocol.ErrorCodes.PERMISSION_DENIED,
                        ((ProtocolMessage.ErrorResponse) deniedSub).errorCode());

                // Write rejected for viewer
                ProtocolMessage.Response deniedWrite = client.send(
                        new ProtocolMessage.QueryRequest("INSERT INTO pub_t VALUES (2, 'no');"));
                assertInstanceOf(ProtocolMessage.ErrorResponse.class, deniedWrite);
                assertEquals(io.tdb.protocol.ErrorCodes.PERMISSION_DENIED,
                        ((ProtocolMessage.ErrorResponse) deniedWrite).errorCode());
            }
        }
    }

    private static final class RawClient implements AutoCloseable {
        private final Socket socket;
        private final InputStream in;
        private final OutputStream out;

        RawClient(String host, int port) throws IOException {
            this.socket = new Socket(host, port);
            this.socket.setTcpNoDelay(true);
            this.socket.setSoTimeout(15_000);
            this.in = new BufferedInputStream(socket.getInputStream(), 8192);
            this.out = new BufferedOutputStream(socket.getOutputStream(), 8192);
        }

        ProtocolMessage.Response send(ProtocolMessage.Request req) throws IOException {
            FrameCodec.writeFrame(out, ProtocolCodec.encode(req));
            Frame resp = FrameCodec.readFrame(in);
            return ProtocolCodec.decodeResponse(resp);
        }

        void abortRawSocket() throws IOException {
            socket.setSoLinger(true, 0);
            socket.close();
        }

        @Override
        public void close() throws IOException {
            if (!socket.isClosed()) {
                try {
                    FrameCodec.writeFrame(out, ProtocolCodec.encode(ProtocolMessage.CloseRequest.INSTANCE));
                } catch (IOException ignored) {
                    // Best effort.
                }
                socket.close();
            }
        }
    }
}

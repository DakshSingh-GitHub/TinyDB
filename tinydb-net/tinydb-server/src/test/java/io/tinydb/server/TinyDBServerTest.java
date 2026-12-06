package io.tinydb.server;

import io.tinydb.protocol.Frame;
import io.tinydb.protocol.FrameCodec;
import io.tinydb.protocol.OpCode;
import io.tinydb.protocol.ProtocolCodec;
import io.tinydb.protocol.ProtocolMessage;
import io.tinydb.protocol.WireValue;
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

class TinyDBServerTest {

    @TempDir
    Path tempDir;

    @Test
    void sixtyFourConcurrentVirtualThreadClientsMixedWorkload() throws Exception {
        Path dbPath = tempDir.resolve("concurrent.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 128, 15_000, 15_000L);

        try (TinyDBServer server = TinyDBServer.open(dbPath, cfg)) {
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
    void explicitTransactionIsolationBlocksCompetingSessionUntilCommit() throws Exception {
        Path dbPath = tempDir.resolve("isolation.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 32, 15_000, 15_000L);

        try (TinyDBServer server = TinyDBServer.open(dbPath, cfg)) {
            server.start();
            int port = server.port();

            try (RawClient sessionA = new RawClient("127.0.0.1", port);
                 RawClient sessionB = new RawClient("127.0.0.1", port)) {

                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE ledger (id INT PRIMARY KEY, note VARCHAR)")));

                // Session A starts an explicit transaction and inserts a row.
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("BEGIN;")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO ledger VALUES (100, 'from_session_a')")));

                // Session B concurrently attempts SELECT and INSERT; it must wait cleanly.
                CountDownLatch bStarted = new CountDownLatch(1);
                AtomicBoolean bCompleted = new AtomicBoolean(false);
                CountDownLatch bFinished = new CountDownLatch(1);
                List<ProtocolMessage.Response> bResponses = new ArrayList<>();

                Thread sessionBThread = Thread.ofVirtual().start(() -> {
                    bStarted.countDown();
                    try {
                        ProtocolMessage.Response sel = sessionB.send(
                                new ProtocolMessage.QueryRequest("SELECT id, note FROM ledger ORDER BY id ASC"));
                        ProtocolMessage.Response ins = sessionB.send(
                                new ProtocolMessage.QueryRequest(
                                        "INSERT INTO ledger VALUES (200, 'from_session_b')"));
                        synchronized (bResponses) {
                            bResponses.add(sel);
                            bResponses.add(ins);
                        }
                        bCompleted.set(true);
                    } catch (IOException e) {
                        throw new RuntimeException(e);
                    } finally {
                        bFinished.countDown();
                    }
                });

                assertTrue(bStarted.await(5, TimeUnit.SECONDS));
                Thread.sleep(200);
                assertFalse(bCompleted.get(),
                        "Session B must wait while Session A holds the transaction lease");

                // Session A commits, releasing the lease.
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("COMMIT;")));

                assertTrue(bFinished.await(10, TimeUnit.SECONDS));
                sessionBThread.join(5_000);
                assertTrue(bCompleted.get());

                synchronized (bResponses) {
                    ProtocolMessage.ResultSetResponse bSel =
                            assertInstanceOf(ProtocolMessage.ResultSetResponse.class, bResponses.get(0));
                    assertEquals(1, bSel.rows().size());
                    assertEquals(new WireValue.IntValue(100L), bSel.rows().get(0).get(0));

                    ProtocolMessage.UpdateOkResponse bIns =
                            assertInstanceOf(ProtocolMessage.UpdateOkResponse.class, bResponses.get(1));
                    assertEquals(1L, bIns.affectedRows());
                }

                // Both rows are visible after B completes.
                ProtocolMessage.ResultSetResponse all = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("SELECT id FROM ledger ORDER BY id ASC")));
                assertEquals(2, all.rows().size());
            }
        }
    }

    @Test
    void abruptDisconnectRollsBackUncommittedTransactionAndUnblocksWaiter() throws Exception {
        Path dbPath = tempDir.resolve("abrupt_disconnect.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 32, 15_000, 15_000L);

        try (TinyDBServer server = TinyDBServer.open(dbPath, cfg)) {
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

                // Session B starts waiting for the lease.
                CountDownLatch bStarted = new CountDownLatch(1);
                CountDownLatch bDone = new CountDownLatch(1);
                ProtocolMessage.Response[] bResult = new ProtocolMessage.Response[1];

                Thread waiter = Thread.ofVirtual().start(() -> {
                    bStarted.countDown();
                    try {
                        bResult[0] = sessionB.send(
                                new ProtocolMessage.QueryRequest("SELECT id, item FROM orders ORDER BY id ASC"));
                    } catch (IOException e) {
                        throw new RuntimeException(e);
                    } finally {
                        bDone.countDown();
                    }
                });

                assertTrue(bStarted.await(5, TimeUnit.SECONDS));
                Thread.sleep(150);
                assertEquals(1L, bDone.getCount(), "Session B should be blocked on Session A's lease");

                // Force-drop Session A's TCP socket without ROLLBACK or CLOSE.
                sessionA.abortRawSocket();

                // Server must roll back row 999 and immediately unblock Session B.
                assertTrue(bDone.await(10, TimeUnit.SECONDS));
                waiter.join(5_000);

                ProtocolMessage.ResultSetResponse rs =
                        assertInstanceOf(ProtocolMessage.ResultSetResponse.class, bResult[0]);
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

        try (TinyDBServer server = TinyDBServer.open(dbPath, cfg)) {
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
    void transactionLeaseTimeoutRollsBackIdleOwnerAndUnblocksWaiter() throws Exception {
        Path dbPath = tempDir.resolve("lease_timeout.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 16, 10_000, 250L);

        try (TinyDBServer server = TinyDBServer.open(dbPath, cfg)) {
            server.start();
            int port = server.port();

            try (RawClient sessionA = new RawClient("127.0.0.1", port);
                 RawClient sessionB = new RawClient("127.0.0.1", port)) {

                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "CREATE TABLE t_timeout (id INT PRIMARY KEY)")));

                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("BEGIN;")));
                assertInstanceOf(ProtocolMessage.UpdateOkResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest(
                                "INSERT INTO t_timeout VALUES (777)")));

                // Session B waits past Session A's 250ms lease timeout; coordinator rolls back A.
                ProtocolMessage.ResultSetResponse bSel = assertInstanceOf(
                        ProtocolMessage.ResultSetResponse.class,
                        sessionB.send(new ProtocolMessage.QueryRequest("SELECT id FROM t_timeout")));
                assertTrue(bSel.rows().isEmpty(), "Timed-out uncommitted row must be rolled back");

                // Session A's next statement is informed that its transaction was aborted.
                ProtocolMessage.ErrorResponse aErr = assertInstanceOf(
                        ProtocolMessage.ErrorResponse.class,
                        sessionA.send(new ProtocolMessage.QueryRequest("COMMIT;")));
                assertEquals(io.tinydb.protocol.ErrorCodes.TX_ABORTED, aErr.errorCode());
            }
        }
    }

    @Test
    void connectionCapRejectsExcessClientsAndGracefulShutdownPersistsCommittedData() throws Exception {
        Path dbPath = tempDir.resolve("cap_and_shutdown.db");
        ServerConfig cfg = new ServerConfig("127.0.0.1", 0, 2, 10_000, 10_000L);

        TinyDBServer server = TinyDBServer.open(dbPath, cfg);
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
        try (TinyDBServer reopened = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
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

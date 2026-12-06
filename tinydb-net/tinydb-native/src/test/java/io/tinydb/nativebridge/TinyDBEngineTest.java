package io.tinydb.nativebridge;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import java.nio.file.Path;
import java.util.List;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

class TinyDBEngineTest {

    @TempDir
    Path tempDir;

    @Test
    void crudIndexOrderLimitAndAllDataTypes() {
        Path dbPath = tempDir.resolve("types.db");
        try (TinyDBEngine engine = TinyDBEngine.open(dbPath)) {
            assertEquals(2, engine.abiVersion());

            QueryResponse create = engine.execute(
                    "CREATE TABLE items ("
                            + "id INT PRIMARY KEY, "
                            + "score DOUBLE, "
                            + "label VARCHAR, "
                            + "active BOOL)");
            assertTrue(create.ok(), create.message());

            QueryResponse idx = engine.execute("CREATE INDEX idx_items_score ON items (score)");
            assertTrue(idx.ok(), idx.message());

            // Boundary INT64, negative numbers, DOUBLE, empty string, UTF-8 multibyte, BOOL, and NULLs.
            assertTrue(engine.execute(
                    "INSERT INTO items VALUES (-9223372036854775807, -123.456, '', FALSE)").ok());
            assertTrue(engine.execute(
                    "INSERT INTO items VALUES (0, 0.0, '日本語-Ümlaut-αβγ', TRUE)").ok());
            assertTrue(engine.execute(
                    "INSERT INTO items VALUES (9223372036854775807, 3.141592653589793, 'max_row', TRUE)").ok());
            assertTrue(engine.execute(
                    "INSERT INTO items VALUES (42, NULL, NULL, NULL)").ok());

            // ORDER BY + LIMIT
            QueryResponse ordered = engine.execute(
                    "SELECT id, score, label, active FROM items ORDER BY id ASC LIMIT 3");
            assertTrue(ordered.ok(), ordered.message());
            assertEquals(List.of("id", "score", "label", "active"), ordered.columns());
            assertEquals(3, ordered.rows().size());

            // Row 0: min int64, negative double, empty string, false
            List<CellValue> r0 = ordered.rows().get(0);
            assertEquals(new CellValue.IntVal(-9223372036854775807L), r0.get(0));
            assertEquals(-123.456, assertInstanceOf(CellValue.DoubleVal.class, r0.get(1)).value(), 1e-12);
            assertEquals(new CellValue.StringVal(""), r0.get(2));
            assertEquals(new CellValue.BoolVal(false), r0.get(3));

            // Row 1: zero, UTF-8 multibyte string, true
            List<CellValue> r1 = ordered.rows().get(1);
            assertEquals(new CellValue.IntVal(0L), r1.get(0));
            assertEquals(0.0, assertInstanceOf(CellValue.DoubleVal.class, r1.get(1)).value(), 1e-12);
            assertEquals(new CellValue.StringVal("日本語-Ümlaut-αβγ"), r1.get(2));
            assertEquals(new CellValue.BoolVal(true), r1.get(3));

            // Row 2: NULL values across DOUBLE, VARCHAR, BOOL
            List<CellValue> r2 = ordered.rows().get(2);
            assertEquals(new CellValue.IntVal(42L), r2.get(0));
            assertEquals(CellValue.NullVal.INSTANCE, r2.get(1));
            assertEquals(CellValue.NullVal.INSTANCE, r2.get(2));
            assertEquals(CellValue.NullVal.INSTANCE, r2.get(3));

            // Indexed lookup
            QueryResponse byIndex = engine.execute(
                    "SELECT id, label FROM items WHERE score = 3.141592653589793");
            assertTrue(byIndex.ok(), byIndex.message());
            assertTrue(byIndex.usedIndex(), "Expected index scan on idx_items_score");
            assertEquals(1, byIndex.rows().size());
            assertEquals(new CellValue.IntVal(9223372036854775807L), byIndex.rows().get(0).get(0));
            assertEquals(new CellValue.StringVal("max_row"), byIndex.rows().get(0).get(1));

            // UPDATE & DELETE
            QueryResponse upd = engine.execute("UPDATE items SET label = 'updated' WHERE id = 42");
            assertTrue(upd.ok(), upd.message());
            assertEquals(1L, upd.affectedRows());

            QueryResponse del = engine.execute("DELETE FROM items WHERE id = 0");
            assertTrue(del.ok(), del.message());
            assertEquals(1L, del.affectedRows());

            QueryResponse remaining = engine.execute("SELECT id FROM items ORDER BY id ASC");
            assertEquals(3, remaining.rows().size());
        }
    }

    @Test
    void transactionsRollbackCommitAndPersistenceAcrossReopen() {
        Path dbPath = tempDir.resolve("tx_persist.db");
        try (TinyDBEngine engine = TinyDBEngine.open(dbPath)) {
            assertTrue(engine.execute("CREATE TABLE accounts (id INT PRIMARY KEY, balance INT)").ok());
            assertFalse(engine.inTransaction());

            // Rolled-back transaction must not persist.
            assertTrue(engine.execute("BEGIN;").ok());
            assertTrue(engine.inTransaction());
            assertTrue(engine.execute("INSERT INTO accounts VALUES (1, 100)").ok());
            assertTrue(engine.execute("ROLLBACK;").ok());
            assertFalse(engine.inTransaction());

            QueryResponse afterRollback = engine.execute("SELECT id, balance FROM accounts");
            assertTrue(afterRollback.ok());
            assertTrue(afterRollback.rows().isEmpty());

            // Committed transaction must persist across reopen.
            assertTrue(engine.execute("BEGIN;").ok());
            assertTrue(engine.inTransaction());
            assertTrue(engine.execute("INSERT INTO accounts VALUES (2, 500)").ok());
            assertTrue(engine.execute("COMMIT;").ok());
            assertFalse(engine.inTransaction());

            engine.checkpoint();
        }

        // Reopen and verify committed row persisted.
        try (TinyDBEngine reopened = TinyDBEngine.open(dbPath)) {
            QueryResponse rows = reopened.execute("SELECT id, balance FROM accounts");
            assertTrue(rows.ok(), rows.message());
            assertEquals(1, rows.rows().size());
            assertEquals(new CellValue.IntVal(2L), rows.rows().get(0).get(0));
            assertEquals(new CellValue.IntVal(500L), rows.rows().get(0).get(1));
        }
    }

    @Test
    void errorPropagationAndPostCloseSafety() {
        Path dbPath = tempDir.resolve("errors.db");
        TinyDBEngine engine = TinyDBEngine.open(dbPath);
        try {
            assertTrue(engine.execute("CREATE TABLE users (id INT PRIMARY KEY, name VARCHAR)").ok());
            assertTrue(engine.execute("INSERT INTO users VALUES (1, 'alice')").ok());

            // Syntax error
            QueryResponse syntaxErr = engine.execute("SELEC * FORM users");
            assertFalse(syntaxErr.ok());
            assertEquals(5, syntaxErr.errorCode());
            assertFalse(syntaxErr.message().isBlank());

            // Duplicate primary key
            QueryResponse dupErr = engine.execute("INSERT INTO users VALUES (1, 'bob')");
            assertFalse(dupErr.ok());
            assertTrue(dupErr.errorCode() == 4 || dupErr.errorCode() == 7,
                    "Expected DuplicateKey (4) or ConstraintViolation (7), got " + dupErr.errorCode());
            assertFalse(dupErr.message().isBlank());

            // Missing table
            QueryResponse missingErr = engine.execute("SELECT * FROM nonexistent_table");
            assertFalse(missingErr.ok());
            assertFalse(missingErr.message().isBlank());
        } finally {
            engine.close();
        }

        // Double close must be safe and idempotent; subsequent calls must throw IllegalStateException.
        assertTrue(engine.isClosed());
        engine.close();
        assertThrows(IllegalStateException.class, () -> engine.execute("SELECT 1"));
        assertThrows(IllegalStateException.class, engine::checkpoint);
        assertThrows(IllegalStateException.class, engine::inTransaction);
    }

    @Test
    void nativeMemoryLeakSanityLoop() {
        Path dbPath = tempDir.resolve("leak_check.db");
        try (TinyDBEngine engine = TinyDBEngine.open(dbPath)) {
            assertTrue(engine.execute("CREATE TABLE kv (id INT PRIMARY KEY, payload VARCHAR)").ok());

            final int iterations = 2_500;
            String payload = "payload-value-0123456789-abcdefghijklmnopqrstuvwxyz";
            for (int i = 1; i <= iterations; i++) {
                QueryResponse ins = engine.execute(
                        "INSERT INTO kv VALUES (" + i + ", '" + payload + "-" + i + "')");
                assertTrue(ins.ok(), "Insert failed at iteration " + i + ": " + ins.message());

                if (i % 5 == 0) {
                    QueryResponse sel = engine.execute("SELECT id, payload FROM kv WHERE id = " + i);
                    assertTrue(sel.ok(), "Select failed at iteration " + i + ": " + sel.message());
                    assertEquals(1, sel.rows().size());
                    assertEquals(new CellValue.IntVal(i), sel.rows().get(0).get(0));
                }
            }

            QueryResponse total = engine.execute("SELECT id FROM kv");
            assertTrue(total.ok());
            assertEquals(iterations, total.rows().size());

            // Measure RSS delta across 2,000 consecutive SELECT queries returning large payloads
            // after warmup to verify deterministic tinydb_free_result without unbounded native growth.
            for (int w = 0; w < 200; w++) {
                assertTrue(engine.execute("SELECT id, payload FROM kv WHERE id = 1").ok());
            }
            long rssBeforeKb = readProcessRssKb();
            for (int q = 1; q <= 2_000; q++) {
                int target = (q % iterations) + 1;
                QueryResponse sel = engine.execute("SELECT id, payload FROM kv WHERE id = " + target);
                assertTrue(sel.ok());
                assertEquals(1, sel.rows().size());
            }
            long rssAfterKb = readProcessRssKb();
            if (rssBeforeKb > 0 && rssAfterKb > 0) {
                long deltaKb = rssAfterKb - rssBeforeKb;
                assertTrue(deltaKb < 64L * 1024L,
                        "Unexpected RSS growth during 2,000 native queries: deltaKb=" + deltaKb);
            }
        }
    }

    @Test
    void concurrentVirtualThreadsAndCloseNeverCrash() throws Exception {
        Path dbPath = tempDir.resolve("concurrent_close.db");
        TinyDBEngine engine = TinyDBEngine.open(dbPath);
        assertTrue(engine.execute("CREATE TABLE t (id INT PRIMARY KEY, v INT)").ok());

        int workers = 16;
        java.util.concurrent.CountDownLatch started = new java.util.concurrent.CountDownLatch(workers);
        try (var pool = java.util.concurrent.Executors.newVirtualThreadPerTaskExecutor()) {
            List<java.util.concurrent.Future<?>> futures = new java.util.ArrayList<>(workers);
            for (int w = 0; w < workers; w++) {
                final int base = w * 100;
                futures.add(pool.submit(() -> {
                    started.countDown();
                    for (int i = 0; i < 50; i++) {
                        try {
                            engine.execute("INSERT INTO t VALUES (" + (base + i) + ", " + i + ")");
                        } catch (IllegalStateException expectedAfterClose) {
                            break;
                        }
                    }
                    return null;
                }));
            }
            assertTrue(started.await(5, java.util.concurrent.TimeUnit.SECONDS));
            Thread.sleep(20);
            engine.close();
            for (var f : futures) {
                f.get(15, java.util.concurrent.TimeUnit.SECONDS);
            }
        }
        assertTrue(engine.isClosed());
        assertThrows(IllegalStateException.class, () -> engine.execute("SELECT * FROM t"));
    }

    @Test
    void concurrentSessionsExecuteMvccSnapshotsAndAutoRollbackOnClose() {
        Path dbPath = tempDir.resolve("sessions.db");
        try (TinyDBEngine engine = TinyDBEngine.open(dbPath)) {
            assertEquals(2, engine.abiVersion());
            assertTrue(engine.execute("CREATE TABLE items (id INT PRIMARY KEY, qty INT)").ok());
            assertTrue(engine.execute("INSERT INTO items VALUES (1, 10)").ok());

            try (TinyDBSession s1 = engine.openSession();
                 TinyDBSession s2 = engine.openSession()) {
                assertTrue(s1.execute("BEGIN;").ok());
                assertTrue(s1.inTransaction());
                assertTrue(s1.execute("INSERT INTO items VALUES (2, 20)").ok());

                // s2 does not block on s1 and sees only committed row 1.
                QueryResponse r2 = s2.execute("SELECT id FROM items ORDER BY id ASC");
                assertTrue(r2.ok());
                assertEquals(1, r2.rows().size());
                assertEquals(1L, ((CellValue.IntVal) r2.rows().get(0).get(0)).value());
            }

            // s1 closed without COMMIT -> row 2 automatically rolled back.
            QueryResponse after = engine.execute("SELECT id FROM items ORDER BY id ASC");
            assertTrue(after.ok());
            assertEquals(1, after.rows().size());
        }
    }

    private static long readProcessRssKb() {
        try {
            long pid = ProcessHandle.current().pid();
            Process proc = new ProcessBuilder("ps", "-o", "rss=", "-p", Long.toString(pid))
                    .redirectErrorStream(true)
                    .start();
            String output = new String(proc.getInputStream().readAllBytes(),
                    java.nio.charset.StandardCharsets.UTF_8).trim();
            proc.waitFor();
            return output.isEmpty() ? -1L : Long.parseLong(output);
        } catch (Exception e) {
            return -1L;
        }
    }
}

package io.tinydb.jdbc;

import io.tinydb.server.ServerConfig;
import io.tinydb.server.TinyDBServer;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import java.nio.file.Path;
import java.sql.Connection;
import java.sql.Driver;
import java.sql.DriverManager;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.sql.Statement;
import java.sql.Types;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

class TinyDBJdbcTest {

    @TempDir
    Path tempDir;

    @Test
    void driverDiscoveryDdlDmlTypedResultSetMetaDataAndWasNull() throws Exception {
        Path dbPath = tempDir.resolve("jdbc_crud.db");
        try (TinyDBServer server = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            String url = "jdbc:tinydb://127.0.0.1:" + server.port();

            Driver driver = DriverManager.getDriver(url);
            assertInstanceOf(TinyDBDriver.class, driver);
            assertFalse(driver.acceptsURL("jdbc:postgresql://127.0.0.1:5432/test"));

            try (Connection conn = DriverManager.getConnection(url);
                 Statement stmt = conn.createStatement()) {

                assertTrue(conn.isValid(5));
                assertTrue(conn.getAutoCommit());
                assertEquals(conn, stmt.getConnection());

                assertFalse(stmt.execute(
                        "CREATE TABLE products ("
                                + "id INT PRIMARY KEY, "
                                + "price DOUBLE, "
                                + "name VARCHAR, "
                                + "in_stock BOOL)"));

                assertEquals(1, stmt.executeUpdate(
                        "INSERT INTO products VALUES (1, 19.99, 'Widget-αβγ', TRUE)"));
                assertEquals(1, stmt.executeUpdate(
                        "INSERT INTO products VALUES (2, NULL, NULL, NULL)"));
                assertEquals(1, stmt.executeUpdate(
                        "INSERT INTO products VALUES (3, 0.0, '', FALSE)"));

                try (ResultSet rs = stmt.executeQuery(
                        "SELECT id, price, name, in_stock FROM products ORDER BY id ASC")) {

                    ResultSetMetaData meta = rs.getMetaData();
                    assertEquals(4, meta.getColumnCount());
                    assertEquals("id", meta.getColumnName(1));
                    assertEquals("price", meta.getColumnLabel(2));
                    assertEquals("name", meta.getColumnName(3));
                    assertEquals("in_stock", meta.getColumnLabel(4));

                    assertEquals(Types.BIGINT, meta.getColumnType(1));
                    assertEquals("INT64", meta.getColumnTypeName(1));
                    assertEquals(Types.DOUBLE, meta.getColumnType(2));
                    assertEquals("DOUBLE", meta.getColumnTypeName(2));
                    assertEquals(Types.VARCHAR, meta.getColumnType(3));
                    assertEquals("VARCHAR", meta.getColumnTypeName(3));
                    assertEquals(Types.BOOLEAN, meta.getColumnType(4));
                    assertEquals("BOOL", meta.getColumnTypeName(4));

                    // Row 1: non-null values accessed by 1-based index AND case-insensitive labels
                    assertTrue(rs.next());
                    assertEquals(1, rs.getInt(1));
                    assertFalse(rs.wasNull());
                    assertEquals(1L, rs.getLong("ID"));
                    assertFalse(rs.wasNull());
                    assertEquals(19.99, rs.getDouble("PrIcE"), 1e-9);
                    assertFalse(rs.wasNull());
                    assertEquals("Widget-αβγ", rs.getString("NAME"));
                    assertFalse(rs.wasNull());
                    assertTrue(rs.getBoolean("IN_STOCK"));
                    assertFalse(rs.wasNull());
                    assertEquals(1L, rs.getObject(1));

                    // Row 2: NULL values and accurate wasNull()
                    assertTrue(rs.next());
                    assertEquals(2L, rs.getLong(1));
                    assertFalse(rs.wasNull());

                    assertEquals(0.0, rs.getDouble(2));
                    assertTrue(rs.wasNull());

                    assertNull(rs.getString("name"));
                    assertTrue(rs.wasNull());

                    assertFalse(rs.getBoolean("in_stock"));
                    assertTrue(rs.wasNull());

                    assertNull(rs.getObject("price"));
                    assertTrue(rs.wasNull());

                    // Row 3: empty string and false boolean (non-null)
                    assertTrue(rs.next());
                    assertEquals(3, rs.getInt("id"));
                    assertEquals("", rs.getString(3));
                    assertFalse(rs.wasNull());
                    assertFalse(rs.getBoolean(4));
                    assertFalse(rs.wasNull());

                    assertFalse(rs.next());
                }

                // execute() returning true for SELECT and getResultSet()
                assertTrue(stmt.execute("SELECT id FROM products WHERE id = 1"));
                assertEquals(-1, stmt.getUpdateCount());
                try (ResultSet rs = stmt.getResultSet()) {
                    assertTrue(rs.next());
                    assertEquals(1, rs.getInt(1));
                }

                // Error mapping to SQLException with SQLState and vendor error code
                SQLException dupEx = assertThrows(SQLException.class,
                        () -> stmt.executeUpdate("INSERT INTO products VALUES (1, 1.0, 'dup', TRUE)"));
                assertTrue("23505".equals(dupEx.getSQLState()) || "23000".equals(dupEx.getSQLState()),
                        "Unexpected SQLState: " + dupEx.getSQLState());

                SQLException syntaxEx = assertThrows(SQLException.class,
                        () -> stmt.executeQuery("NOT VALID SQL"));
                assertEquals("42601", syntaxEx.getSQLState());
                assertEquals(5, syntaxEx.getErrorCode());

                // Unsupported optional JDBC methods throw SQLFeatureNotSupportedException
                assertThrows(SQLFeatureNotSupportedException.class,
                        () -> conn.prepareCall("{call foo()}"));
            }
        }
    }

    @Test
    void manualTransactionsCommitRollbackAndIsValidAfterClose() throws Exception {
        Path dbPath = tempDir.resolve("jdbc_tx.db");
        try (TinyDBServer server = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            String url = "jdbc:tinydb://127.0.0.1:" + server.port();

            Connection conn = DriverManager.getConnection(url);
            try (Statement stmt = conn.createStatement()) {
                stmt.executeUpdate("CREATE TABLE tx_items (id INT PRIMARY KEY, val VARCHAR)");

                // Rollback path
                conn.setAutoCommit(false);
                assertFalse(conn.getAutoCommit());
                stmt.executeUpdate("INSERT INTO tx_items VALUES (1, 'will_rollback')");
                conn.rollback();

                try (ResultSet rs = stmt.executeQuery("SELECT id FROM tx_items")) {
                    assertFalse(rs.next(), "Rolled back row must not exist");
                }

                // Commit path
                stmt.executeUpdate("INSERT INTO tx_items VALUES (2, 'will_commit')");
                conn.commit();

                // Verify from a second independent JDBC connection (proves lease was released on commit)
                try (Connection other = DriverManager.getConnection(url);
                     Statement otherStmt = other.createStatement();
                     ResultSet rs = otherStmt.executeQuery("SELECT id, val FROM tx_items")) {
                    assertTrue(rs.next());
                    assertEquals(2, rs.getInt("id"));
                    assertEquals("will_commit", rs.getString("val"));
                    assertFalse(rs.next());
                }

                conn.setAutoCommit(true);
                assertTrue(conn.getAutoCommit());
            } finally {
                conn.close();
            }

            assertTrue(conn.isClosed());
            assertFalse(conn.isValid(2));
        }
    }

    @Test
    void multiConnectionConcurrentJdbcQueries() throws Exception {
        Path dbPath = tempDir.resolve("jdbc_concurrent.db");
        try (TinyDBServer server = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            String url = "jdbc:tinydb://127.0.0.1:" + server.port();

            try (Connection setup = DriverManager.getConnection(url);
                 Statement stmt = setup.createStatement()) {
                stmt.executeUpdate("CREATE TABLE metrics (id INT PRIMARY KEY, amount DOUBLE)");
            }

            final int workers = 24;
            List<Future<?>> futures = new ArrayList<>(workers);
            try (ExecutorService pool = Executors.newVirtualThreadPerTaskExecutor()) {
                for (int i = 1; i <= workers; i++) {
                    final int id = i;
                    futures.add(pool.submit(() -> {
                        try (Connection conn = DriverManager.getConnection(url);
                             Statement stmt = conn.createStatement()) {
                            assertTrue(conn.isValid(5));
                            assertEquals(1, stmt.executeUpdate(
                                    "INSERT INTO metrics VALUES (" + id + ", " + (id * 1.5) + ")"));
                            try (ResultSet rs = stmt.executeQuery(
                                    "SELECT id, amount FROM metrics WHERE id = " + id)) {
                                assertTrue(rs.next());
                                assertEquals(id, rs.getInt("ID"));
                                assertEquals(id * 1.5, rs.getDouble("AMOUNT"), 1e-9);
                                assertFalse(rs.next());
                            }
                        }
                        return null;
                    }));
                }

                for (Future<?> f : futures) {
                    f.get(30, TimeUnit.SECONDS);
                }
            }

            try (Connection verify = DriverManager.getConnection(url);
                 Statement stmt = verify.createStatement();
                 ResultSet rs = stmt.executeQuery("SELECT id FROM metrics")) {
                int count = 0;
                while (rs.next()) {
                    count++;
                }
                assertEquals(workers, count);
            }
        }
    }

    @Test
    void concurrentRepeatableReadSnapshotIsolationDoesNotBlock() throws Exception {
        Path dbPath = tempDir.resolve("jdbc_repeatable_read.db");
        try (TinyDBServer server = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            String url = "jdbc:tinydb://127.0.0.1:" + server.port();

            try (Connection setup = DriverManager.getConnection(url);
                 Statement stmt = setup.createStatement()) {
                stmt.executeUpdate("CREATE TABLE accounts (id INT PRIMARY KEY, bal INT)");
                stmt.executeUpdate("INSERT INTO accounts VALUES (1, 100)");
            }

            try (Connection c1 = DriverManager.getConnection(url);
                 Connection c2 = DriverManager.getConnection(url)) {
                c1.setTransactionIsolation(Connection.TRANSACTION_REPEATABLE_READ);
                c2.setTransactionIsolation(Connection.TRANSACTION_REPEATABLE_READ);
                assertEquals(Connection.TRANSACTION_REPEATABLE_READ, c1.getTransactionIsolation());
                assertEquals(Connection.TRANSACTION_REPEATABLE_READ, c2.getTransactionIsolation());

                c1.setAutoCommit(false);
                c2.setAutoCommit(false);

                try (Statement s1 = c1.createStatement();
                     Statement s2 = c2.createStatement()) {
                    try (ResultSet rs1 = s1.executeQuery("SELECT bal FROM accounts WHERE id = 1")) {
                        assertTrue(rs1.next());
                        assertEquals(100, rs1.getInt(1));
                    }

                    // c2 updates and commits concurrently while c1 holds an open snapshot.
                    assertEquals(1, s2.executeUpdate("UPDATE accounts SET bal = 250 WHERE id = 1"));
                    c2.commit();

                    // c1 continues to observe its repeatable-read snapshot (bal = 100).
                    try (ResultSet rs1Again = s1.executeQuery("SELECT bal FROM accounts WHERE id = 1")) {
                        assertTrue(rs1Again.next());
                        assertEquals(100, rs1Again.getInt(1));
                    }
                    c1.commit();
                }
            }
        }
    }

    @Test
    void concurrentSerializableTransactionsTriggerSsiSqlState40001() throws Exception {
        Path dbPath = tempDir.resolve("jdbc_serializable_ssi.db");
        try (TinyDBServer server = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            String url = "jdbc:tinydb://127.0.0.1:" + server.port();

            try (Connection setup = DriverManager.getConnection(url);
                 Statement stmt = setup.createStatement()) {
                stmt.executeUpdate("CREATE TABLE ssi_tbl (id INT PRIMARY KEY, val INT)");
                stmt.executeUpdate("INSERT INTO ssi_tbl VALUES (1, 10)");
                stmt.executeUpdate("INSERT INTO ssi_tbl VALUES (2, 20)");
            }

            try (Connection c1 = DriverManager.getConnection(url);
                 Connection c2 = DriverManager.getConnection(url)) {
                c1.setTransactionIsolation(Connection.TRANSACTION_SERIALIZABLE);
                c2.setTransactionIsolation(Connection.TRANSACTION_SERIALIZABLE);
                assertEquals(Connection.TRANSACTION_SERIALIZABLE, c1.getTransactionIsolation());

                c1.setAutoCommit(false);
                c2.setAutoCommit(false);

                try (Statement s1 = c1.createStatement();
                     Statement s2 = c2.createStatement()) {
                    try (ResultSet r1 = s1.executeQuery("SELECT val FROM ssi_tbl WHERE id = 2")) {
                        assertTrue(r1.next());
                    }
                    try (ResultSet r2 = s2.executeQuery("SELECT val FROM ssi_tbl WHERE id = 1")) {
                        assertTrue(r2.next());
                    }

                    java.sql.SQLException ssiEx = null;
                    boolean c1Ok = false;
                    try {
                        s1.executeUpdate("UPDATE ssi_tbl SET val = 11 WHERE id = 1");
                        c1Ok = true;
                    } catch (java.sql.SQLException ex) {
                        ssiEx = ex;
                    }

                    boolean c2Ok = false;
                    try {
                        s2.executeUpdate("UPDATE ssi_tbl SET val = 22 WHERE id = 2");
                        c2Ok = true;
                    } catch (java.sql.SQLException ex) {
                        if (ssiEx == null) {
                            ssiEx = ex;
                        }
                    }

                    if (c1Ok) {
                        try {
                            c1.commit();
                        } catch (java.sql.SQLException ex) {
                            if (ssiEx == null) {
                                ssiEx = ex;
                            }
                        }
                    }
                    if (c2Ok) {
                        try {
                            c2.commit();
                        } catch (java.sql.SQLException ex) {
                            if (ssiEx == null) {
                                ssiEx = ex;
                            }
                        }
                    }
                    assertTrue(ssiEx != null, "Expected SSI SQLException with SQLState 40001");
                    assertEquals("40001", ssiEx.getSQLState());
                }
            }
        }
    }

    @Test
    void savepointRollbackPreservesOuterTransactionAndCommitsPriorWrites() throws Exception {
        Path dbPath = tempDir.resolve("jdbc_savepoint.db");
        try (TinyDBServer server = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            String url = "jdbc:tinydb://127.0.0.1:" + server.port();

            try (Connection conn = DriverManager.getConnection(url);
                 Statement stmt = conn.createStatement()) {
                stmt.executeUpdate("CREATE TABLE sp_tbl (id INT PRIMARY KEY, name VARCHAR)");
                conn.setAutoCommit(false);

                stmt.executeUpdate("INSERT INTO sp_tbl VALUES (1, 'before_sp')");
                java.sql.Savepoint sp = conn.setSavepoint("sp1");
                assertEquals("sp1", sp.getSavepointName());

                stmt.executeUpdate("INSERT INTO sp_tbl VALUES (2, 'after_sp')");
                conn.rollback(sp);

                stmt.executeUpdate("INSERT INTO sp_tbl VALUES (3, 'after_rollback_sp')");
                conn.commit();

                conn.setAutoCommit(true);
                try (ResultSet rs = stmt.executeQuery("SELECT id FROM sp_tbl ORDER BY id ASC")) {
                    assertTrue(rs.next());
                    assertEquals(1, rs.getInt(1));
                    assertTrue(rs.next());
                    assertEquals(3, rs.getInt(1));
                    assertFalse(rs.next());
                }
            }
        }
    }

    @Test
    void urlParsingPropertyPrecedenceAndDbSelection() throws Exception {
        // IPv6 literal, path, URL-encoded password, and Properties overriding query params.
        java.util.Properties overrides = new java.util.Properties();
        overrides.setProperty("fetchSize", "25");
        TinyDBDriver.ConnectionParams cp = TinyDBDriver.parseConnectionParams(
                "jdbc:tinydb://[::1]:9091/sub/my.db?user=tdb&password=a%26b%3Dc%251&fetchSize=10&createIfMissing=false",
                overrides);
        assertEquals("::1", cp.host());
        assertEquals(9091, cp.port());
        assertEquals("sub/my.db", cp.dbPath());
        assertEquals("tdb", cp.user());
        assertEquals("a&b=c%1", cp.password());
        assertEquals(25, cp.defaultFetchSize());
        assertFalse(cp.createIfMissing());

        TinyDBDriver drv = new TinyDBDriver();
        assertTrue(drv.getPropertyInfo("jdbc:tinydb://localhost:9090", null).length >= 6);

        // ssl=true with unreachable port fails with SQLState 08001 (TLS client path is now active)
        SQLException sslEx = assertThrows(SQLException.class, () ->
                DriverManager.getConnection("jdbc:tinydb://127.0.0.1:1?ssl=true&connectTimeout=500"));
        assertEquals("08001", sslEx.getSQLState());

        // DB selection via URL path segment opens the target .db file.
        Path defaultDb = tempDir.resolve("default_srv.db");
        Path altDb = tempDir.resolve("alt_srv.db");
        try (TinyDBServer server = TinyDBServer.open(defaultDb, ServerConfig.onPort(0))) {
            server.start();
            String encodedAlt = java.net.URLEncoder.encode(altDb.toString(), java.nio.charset.StandardCharsets.UTF_8);
            String url = "jdbc:tinydb://127.0.0.1:" + server.port() + "/" + encodedAlt;
            try (Connection conn = DriverManager.getConnection(url);
                 Statement stmt = conn.createStatement()) {
                stmt.executeUpdate("CREATE TABLE alt_tbl (id INT PRIMARY KEY)");
                stmt.executeUpdate("INSERT INTO alt_tbl VALUES (7)");
                try (ResultSet rs = stmt.executeQuery("SELECT id FROM alt_tbl")) {
                    assertTrue(rs.next());
                    assertEquals(7, rs.getInt(1));
                }
            }
            assertEquals(2, server.openDatabaseCount());
        }
    }

    @Test
    void preparedStatementAllTypesBatchAndGeneratedKeys() throws Exception {
        Path dbPath = tempDir.resolve("jdbc_ps.db");
        try (TinyDBServer server = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            String url = "jdbc:tinydb://127.0.0.1:" + server.port();

            try (Connection conn = DriverManager.getConnection(url)) {
                try (Statement st = conn.createStatement()) {
                    st.executeUpdate(
                            "CREATE TABLE ps_tbl ("
                                    + "id INT PRIMARY KEY, "
                                    + "d DOUBLE, "
                                    + "s VARCHAR, "
                                    + "b BOOL, "
                                    + "bl BLOB, "
                                    + "ts TIMESTAMP, "
                                    + "dt DATE, "
                                    + "j JSON)");
                }

                byte[] blob = new byte[]{1, 2, 3, (byte) 0xFE};
                java.sql.Date sqlDate = java.sql.Date.valueOf("2026-12-26");
                java.sql.Timestamp sqlTs = java.sql.Timestamp.from(java.time.Instant.ofEpochSecond(1_766_707_200L, 123_000L));

                // RETURN_GENERATED_KEYS on INSERT via PreparedStatement
                try (java.sql.PreparedStatement ps = conn.prepareStatement(
                        "INSERT INTO ps_tbl VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
                        Statement.RETURN_GENERATED_KEYS)) {
                    // Out-of-range index throws 07009
                    assertEquals("07009", assertThrows(SQLException.class, () -> ps.setInt(9, 1)).getSQLState());
                    // Unbound parameter throws 07001
                    assertEquals("07001", assertThrows(SQLException.class, ps::executeUpdate).getSQLState());

                    ps.setLong(1, 1L);
                    ps.setDouble(2, 3.5);
                    ps.setString(3, "hello");
                    ps.setBoolean(4, true);
                    ps.setBytes(5, blob);
                    ps.setTimestamp(6, sqlTs);
                    ps.setDate(7, sqlDate);
                    ps.setObject(8, "{\"k\":42}");
                    assertEquals(1, ps.executeUpdate());

                    try (ResultSet keys = ps.getGeneratedKeys()) {
                        assertTrue(keys.next());
                        assertEquals(1L, keys.getLong(1));
                        assertFalse(keys.next());
                    }
                }

                // Double-close is idempotent
                java.sql.PreparedStatement closeTest = conn.prepareStatement("SELECT id FROM ps_tbl");
                closeTest.close();
                closeTest.close();
                assertTrue(closeTest.isClosed());

                // Query back with PreparedStatement and verify typed values
                try (java.sql.PreparedStatement sel = conn.prepareStatement(
                        "SELECT id, d, s, b, bl, ts, dt, j FROM ps_tbl WHERE id = ?")) {
                    sel.setLong(1, 1L);
                    try (ResultSet rs = sel.executeQuery()) {
                        assertTrue(rs.next());
                        assertEquals(1L, rs.getLong(1));
                        assertEquals(3.5, rs.getDouble(2), 1e-9);
                        assertEquals("hello", rs.getString(3));
                        assertTrue(rs.getBoolean(4));
                        org.junit.jupiter.api.Assertions.assertArrayEquals(blob, (byte[]) rs.getObject(5));
                        assertEquals(sqlTs.toInstant(), ((java.sql.Timestamp) rs.getObject(6)).toInstant());
                        assertEquals(sqlDate, rs.getObject(7));
                        assertEquals("{\"k\":42}", rs.getString(8));
                    }
                }

                // Batch execution via PreparedStatement
                try (java.sql.PreparedStatement bp = conn.prepareStatement(
                        "INSERT INTO ps_tbl (id, s) VALUES (?, ?)")) {
                    for (int i = 2; i <= 5; i++) {
                        bp.setInt(1, i);
                        bp.setString(2, "batch-" + i);
                        bp.addBatch();
                    }
                    int[] counts = bp.executeBatch();
                    org.junit.jupiter.api.Assertions.assertArrayEquals(new int[]{1, 1, 1, 1}, counts);
                }

                // Statement batch failure throws BatchUpdateException
                try (Statement st = conn.createStatement()) {
                    st.addBatch("INSERT INTO ps_tbl (id, s) VALUES (10, 'ok')");
                    st.addBatch("INSERT INTO ps_tbl (id, s) VALUES (1, 'dup')");
                    java.sql.BatchUpdateException bue = assertThrows(
                            java.sql.BatchUpdateException.class, st::executeBatch);
                    assertEquals(1, bue.getUpdateCounts().length);
                }

                // Statement executeUpdate with RETURN_GENERATED_KEYS
                try (Statement st = conn.createStatement()) {
                    assertEquals(1, st.executeUpdate(
                            "INSERT INTO ps_tbl (id, s) VALUES (20, 'genkey')",
                            Statement.RETURN_GENERATED_KEYS));
                    try (ResultSet keys = st.getGeneratedKeys()) {
                        assertTrue(keys.next());
                        assertEquals(20L, keys.getLong(1));
                    }
                }
            }
        }
    }

    @Test
    void databaseMetaDataAndStreamedResultSet() throws Exception {
        Path dbPath = tempDir.resolve("jdbc_meta_stream.db");
        try (TinyDBServer server = TinyDBServer.open(dbPath, ServerConfig.onPort(0))) {
            server.start();
            String url = "jdbc:tinydb://127.0.0.1:" + server.port();

            try (Connection conn = DriverManager.getConnection(url);
                 Statement stmt = conn.createStatement()) {
                stmt.executeUpdate("CREATE TABLE users_meta (id INT PRIMARY KEY, email VARCHAR NOT NULL, age INT)");
                stmt.executeUpdate("CREATE INDEX idx_users_age ON users_meta (age)");

                java.sql.DatabaseMetaData md = conn.getMetaData();
                assertEquals("TinyDB", md.getDatabaseProductName());
                assertEquals(4, md.getJDBCMajorVersion());
                assertEquals(3, md.getJDBCMinorVersion());
                assertTrue(md.supportsTransactions());
                assertTrue(md.supportsSavepoints());
                assertTrue(md.supportsTransactionIsolationLevel(Connection.TRANSACTION_SERIALIZABLE));

                try (ResultSet rs = md.getCatalogs()) {
                    assertTrue(rs.next());
                    assertEquals("default", rs.getString("TABLE_CAT"));
                }
                try (ResultSet rs = md.getSchemas()) {
                    assertTrue(rs.next());
                    assertEquals("public", rs.getString("TABLE_SCHEM"));
                }
                try (ResultSet rs = md.getTableTypes()) {
                    assertTrue(rs.next());
                    assertEquals("TABLE", rs.getString("TABLE_TYPE"));
                }
                try (ResultSet rs = md.getTables(null, null, "users%", new String[]{"TABLE"})) {
                    assertTrue(rs.next());
                    assertEquals("users_meta", rs.getString("TABLE_NAME"));
                    assertFalse(rs.next());
                }
                try (ResultSet rs = md.getTables(null, null, "%", new String[]{"VIEW"})) {
                    assertFalse(rs.next());
                }
                stmt.executeUpdate("CREATE VIEW users_meta_view AS SELECT id, email FROM users_meta WHERE age >= 18");
                try (ResultSet rs = md.getTables(null, null, "users_meta%", new String[]{"VIEW"})) {
                    assertTrue(rs.next());
                    assertEquals("users_meta_view", rs.getString("TABLE_NAME"));
                    assertEquals("VIEW", rs.getString("TABLE_TYPE"));
                    assertFalse(rs.next());
                }
                stmt.executeUpdate("DROP VIEW users_meta_view");

                // Phase 9.3: AUTO_INCREMENT / SERIAL with Statement.RETURN_GENERATED_KEYS
                stmt.executeUpdate("CREATE TABLE ai_items (id SERIAL PRIMARY KEY, label VARCHAR)");
                int aiInserted = stmt.executeUpdate(
                        "INSERT INTO ai_items (label) VALUES ('first'), ('second')",
                        Statement.RETURN_GENERATED_KEYS);
                assertEquals(2, aiInserted);
                try (ResultSet keys = stmt.getGeneratedKeys()) {
                    assertTrue(keys.next());
                    assertEquals(1L, keys.getLong(1));
                    assertTrue(keys.next());
                    assertEquals(2L, keys.getLong(1));
                    assertFalse(keys.next());
                }
                try (ResultSet rs = md.getColumns(null, null, "users_meta", "%")) {
                    List<String> colNames = new ArrayList<>();
                    while (rs.next()) {
                        colNames.add(rs.getString("COLUMN_NAME"));
                    }
                    assertEquals(List.of("id", "email", "age"), colNames);
                }
                try (ResultSet rs = md.getPrimaryKeys(null, null, "users_meta")) {
                    assertTrue(rs.next());
                    assertEquals("id", rs.getString("COLUMN_NAME"));
                }
                try (ResultSet rs = md.getIndexInfo(null, null, "users_meta", false, false)) {
                    int count = 0;
                    while (rs.next()) {
                        count++;
                    }
                    assertTrue(count >= 2);
                }
                try (ResultSet rs = md.getTypeInfo()) {
                    int typeCount = 0;
                    while (rs.next()) {
                        typeCount++;
                    }
                    assertEquals(10, typeCount);
                }

                // Phase 9.4: NUMERIC exact BigDecimal and UUID round-trip via JDBC
                stmt.executeUpdate("CREATE TABLE ledger_p9 (id UUID PRIMARY KEY, amt NUMERIC(18, 2))");
                String uid = "550e8400-e29b-41d4-a716-446655440000";
                try (java.sql.PreparedStatement ps = conn.prepareStatement("INSERT INTO ledger_p9 VALUES (?, ?)")) {
                    ps.setString(1, uid);
                    ps.setBigDecimal(2, new java.math.BigDecimal("12345.67"));
                    assertEquals(1, ps.executeUpdate());
                }
                try (ResultSet rs = stmt.executeQuery("SELECT id, amt FROM ledger_p9")) {
                    assertTrue(rs.next());
                    assertEquals(uid, rs.getString(1));
                    assertEquals(new java.math.BigDecimal("12345.67"), rs.getBigDecimal(2));
                }

                // Streamed ResultSet with setFetchSize(50) over 500 rows
                stmt.executeUpdate("CREATE TABLE stream_rows (id INT PRIMARY KEY, v VARCHAR)");
                conn.setAutoCommit(false);
                try (java.sql.PreparedStatement ps = conn.prepareStatement("INSERT INTO stream_rows VALUES (?, ?)")) {
                    for (int i = 1; i <= 500; i++) {
                        ps.setInt(1, i);
                        ps.setString(2, "row-" + i);
                        ps.addBatch();
                    }
                    ps.executeBatch();
                }
                conn.commit();
                conn.setAutoCommit(true);

                stmt.setFetchSize(50);
                assertEquals(50, stmt.getFetchSize());
                int seen = 0;
                try (ResultSet rs = stmt.executeQuery("SELECT id, v FROM stream_rows ORDER BY id ASC")) {
                    while (rs.next()) {
                        seen++;
                        assertEquals(seen, rs.getInt(1));
                        assertEquals(seen, rs.getRow());
                    }
                }
                assertEquals(500, seen);

                // Early close releases server cursor cleanly without breaking subsequent queries.
                try (ResultSet rs = stmt.executeQuery("SELECT id FROM stream_rows ORDER BY id ASC")) {
                    assertTrue(rs.next());
                    assertEquals(1, rs.getInt(1));
                }
                try (ResultSet rs = stmt.executeQuery("SELECT COUNT(*) FROM stream_rows")) {
                    assertTrue(rs.next());
                    assertEquals(500L, rs.getLong(1));
                }
            }
        }
    }

    @Test
    void tls13EndToEndServerAndJdbcConnection() throws Exception {
        // --require-tls without cert/key must fail closed.
        assertThrows(IllegalArgumentException.class, () -> new ServerConfig(
                "127.0.0.1", 0, 16, 5000, 5000L, 0, null, null, true));

        Path p12Path = tempDir.resolve("test_server.p12");
        Path certPemPath = tempDir.resolve("test_server_cert.pem");
        Path keyPemPath = tempDir.resolve("test_server_key.pem");
        String storePass = "changeit";
        String keytoolBin = Path.of(System.getProperty("java.home"), "bin", "keytool").toString();

        Process genProc = new ProcessBuilder(
                keytoolBin, "-genkeypair",
                "-alias", "tinydb",
                "-keyalg", "EC",
                "-groupname", "secp256r1",
                "-sigalg", "SHA256withECDSA",
                "-validity", "7",
                "-keystore", p12Path.toString(),
                "-storetype", "PKCS12",
                "-storepass", storePass,
                "-keypass", storePass,
                "-dname", "CN=127.0.0.1",
                "-ext", "san=ip:127.0.0.1,dns:localhost"
        ).redirectErrorStream(true).start();
        String genOut = new String(genProc.getInputStream().readAllBytes(), java.nio.charset.StandardCharsets.UTF_8);
        assertEquals(0, genProc.waitFor(), "keytool -genkeypair failed: " + genOut);

        Process expProc = new ProcessBuilder(
                keytoolBin, "-exportcert", "-rfc",
                "-alias", "tinydb",
                "-keystore", p12Path.toString(),
                "-storepass", storePass,
                "-file", certPemPath.toString()
        ).redirectErrorStream(true).start();
        String expOut = new String(expProc.getInputStream().readAllBytes(), java.nio.charset.StandardCharsets.UTF_8);
        assertEquals(0, expProc.waitFor(), "keytool -exportcert failed: " + expOut);

        java.security.KeyStore ks = java.security.KeyStore.getInstance("PKCS12");
        try (java.io.InputStream is = java.nio.file.Files.newInputStream(p12Path)) {
            ks.load(is, storePass.toCharArray());
        }
        java.security.Key privateKey = ks.getKey("tinydb", storePass.toCharArray());
        String keyPem = "-----BEGIN PRIVATE KEY-----\n"
                + java.util.Base64.getMimeEncoder(64, new byte[]{'\n'}).encodeToString(privateKey.getEncoded())
                + "\n-----END PRIVATE KEY-----\n";
        java.nio.file.Files.writeString(keyPemPath, keyPem, java.nio.charset.StandardCharsets.UTF_8);

        Path dbPath = tempDir.resolve("jdbc_tls.db");
        ServerConfig tlsConfig = new ServerConfig(
                "127.0.0.1", 0, 16, 10_000, 30_000L, 0, certPemPath, keyPemPath, true);

        try (TinyDBServer server = TinyDBServer.open(dbPath, tlsConfig)) {
            server.start();

            // Plaintext client connecting to TLS 1.3 server must fail cleanly without crashing server.
            assertThrows(SQLException.class, () -> {
                try (Connection plain = DriverManager.getConnection(
                        "jdbc:tinydb://127.0.0.1:" + server.port() + "?socketTimeout=1500");
                     Statement st = plain.createStatement()) {
                    st.executeQuery("SELECT 1");
                }
            });

            // TLS 1.3 JDBC connection with truststore succeeds.
            String encodedTs = java.net.URLEncoder.encode(p12Path.toString(), java.nio.charset.StandardCharsets.UTF_8);
            String tlsUrl = "jdbc:tinydb://127.0.0.1:" + server.port()
                    + "?ssl=true&sslTrustStore=" + encodedTs
                    + "&sslTrustStorePassword=" + storePass;
            try (Connection conn = DriverManager.getConnection(tlsUrl);
                 Statement stmt = conn.createStatement()) {
                stmt.executeUpdate("CREATE TABLE secrets (id INT PRIMARY KEY, val VARCHAR)");
                stmt.executeUpdate("INSERT INTO secrets VALUES (1, 'tls13-ok')");
                try (ResultSet rs = stmt.executeQuery("SELECT val FROM secrets WHERE id = 1")) {
                    assertTrue(rs.next());
                    assertEquals("tls13-ok", rs.getString(1));
                }
            }

            // TLS 1.2 client must be rejected (TLSv1.3 only).
            javax.net.ssl.TrustManagerFactory tmf = javax.net.ssl.TrustManagerFactory.getInstance(
                    javax.net.ssl.TrustManagerFactory.getDefaultAlgorithm());
            tmf.init(ks);
            javax.net.ssl.SSLContext tls12Ctx = javax.net.ssl.SSLContext.getInstance("TLSv1.2");
            tls12Ctx.init(null, tmf.getTrustManagers(), null);
            assertThrows(java.io.IOException.class, () -> {
                try (javax.net.ssl.SSLSocket s = (javax.net.ssl.SSLSocket) tls12Ctx.getSocketFactory()
                        .createSocket("127.0.0.1", server.port())) {
                    s.setSoTimeout(2000);
                    s.setEnabledProtocols(new String[]{"TLSv1.2"});
                    s.startHandshake();
                }
            });
        }
    }
}

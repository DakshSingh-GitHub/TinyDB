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
                        () -> conn.prepareStatement("SELECT 1"));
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
}

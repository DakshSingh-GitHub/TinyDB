# TDB — Engineering Context & Session Change Log

> **Last Updated:** 2026-12-26
> **Purpose:** Persistent engineering handoff summarizing the competitive analysis, completed Phase 1–6 engine/server upgrades, verification results, deployment details, and remaining roadmap.

---

## 1. Strategic Positioning & USP (`USP.md`)

A full codebase audit across the C++23 core (`include/`, `src/`), Java 25 FFM/server/JDBC layer (`tdb-java/`), and Next.js 15 web workbench (`tdb-net/`) was written to [`USP.md`](./USP.md), replacing the outdated single-transaction CLI summary.

- **Core USP Thesis:** A portable, single-file relational database combining PostgreSQL-grade transaction semantics (MVCC + Cahill-style SSI + crash-surviving 2PC + ARIES CLR recovery), built-in zero-dependency RBAC stored inside the `.db` file (`__tdb_users` + PBKDF2-HMAC-SHA256), and an out-of-the-box Embedded CLI → Virtual-Thread TCP Server / JDBC → Browser Studio + Cloud Sync stack.
- **Master Roadmap:** Stored in [`implementation_plan.md`](./implementation_plan.md) (6 dependency-ordered phases).

---

## 2. Completed Work — Phase 1: Concurrency & Multi-Tenancy

### 2.1 Fine-Grained C++23 Concurrency (Removed Global `Database::mutex_`)
- **`include/tdb/database.hpp`, `src/database.cpp`**
  - Replaced `Database::mutex_` around `Session::execute()` with per-session `Session::session_mutex_` + `Database::schema_latch_` (`std::shared_mutex`).
  - DML (`SELECT`, `INSERT`, `UPDATE`, `DELETE`) and normal TCL (`BEGIN`, `COMMIT`, `ROLLBACK`, `SAVEPOINT`, `PREPARE TRANSACTION`, `COMMIT PREPARED`) acquire `std::shared_lock(schema_latch_)` and execute concurrently across sessions.
  - DDL (`CREATE/DROP TABLE`, `CREATE INDEX`), `VACUUM`, `CHECKPOINT`, and catalog-touching rollbacks acquire `std::unique_lock(schema_latch_)`.
  - Resolved the `Database::stats()` lock-order hazard by reading `default_session_.in_transaction()` before acquiring `schema_latch_`.
  - Resolved the `LockManager` wait inversion: a session blocking on a tuple `X` lock under `READ COMMITTED` no longer prevents the lock holder from executing `COMMIT`.
- **`include/tdb/query/catalog.hpp`, `src/query/catalog.cpp`**
  - Added `std::shared_ptr<std::mutex> heap_mutex` on `TableInfo` and `std::shared_ptr<std::shared_mutex> tree_latch` on `IndexInfo` (kept `TableInfo` copyable).
  - Added synchronized catalog helpers: `update_table_heap_pages()`, `update_index_root()`, `get_table_first_heap_page()`, `get_index_root_page()`.
- **`include/tdb/index/bplus_tree.hpp`, `src/index/bplus_tree.cpp`**
  - Changed `BPlusTree::tree_latch_` to `std::shared_ptr<std::shared_mutex>` so concurrent `open_index_tree()` / `IndexScanExecutor` instances share the exact same index latch.
- **`src/query/executor.cpp`**
  - Guarded heap page allocation/linking with `table->heap_mutex`, wired shared index latches, and added post-`X`-lock tuple re-reads in `UpdateExecutor` and `DeleteExecutor` so `READ COMMITTED` writers never log stale `before_image`s after waiting.

### 2.2 Multi-Database Multiplexing in `TdbServer`
- **`tdb-java/tdb-server/src/main/java/io/tdb/server/TdbServer.java`**
  - Replaced single `volatile TdbEngine engine` with `ConcurrentHashMap<Path, ManagedEngine>` (each `ManagedEngine` owns its own `ReentrantReadWriteLock`, `Set<TdbSession>`, `openedMtimeMs`, and `temporary` flag).
  - `OPEN_DB` now detaches **only** the calling `ClientSessionHolder` and binds it to the target `ManagedEngine` without disconnecting or rolling back other clients on different databases.
  - Added `openDatabaseCount()` diagnostic accessor and scoped `SCHEMA_INFO`, `CHECKPOINT`, `SAVE_AS`, and `DB_USER_*` operations to each client's bound `ManagedEngine`.

### 2.3 Cross-Platform & Shared Read-Only `DiskManager`
- **`include/tdb/common/config.hpp`**
  - Added `bool read_only{false};` to `Config`.
- **`include/tdb/storage/disk_manager.hpp`, `src/storage/disk_manager.cpp`**
  - Added native Win32 backend (`CreateFileW`, `ReadFile`/`WriteFile` with `OVERLAPPED`, `FlushFileBuffers`, `LockFileEx`) alongside POSIX (`open`, `pread`, `pwrite`, `fsync`, `flock`).
  - Added `read_only` mode using shared file locks (`LOCK_SH | LOCK_NB`), allowing multiple concurrent read-only handles/processes on the same `.db` file while rejecting writes with `ErrorCode::PermissionDenied`.
  - `Database::open()` runs read-only recovery of `max_lsn` / `max_txn_id` without modifying disk; `Database::~Database()` skips checkpoint/WAL deletion on read-only handles.

---

## 3. Completed Work — Phase 2: Storage Engine Hardening & Write Throughput

### 3.1 Persistent Free-Page List & `DROP TABLE` Space Reclamation
- **`include/tdb/common/config.hpp`, `src/query/catalog.cpp`**
  - Bumped `DB_FORMAT_VERSION` to `2` (`DB_FORMAT_VERSION_V1 = 1` retained for backward-compatible reading).
  - Persisted the reusable free-page list at the tail of Page 0's catalog payload.
- **`include/tdb/storage/buffer_pool.hpp`, `src/storage/buffer_pool.cpp`**
  - Added `reclaim_pages()`, `snapshot_reusable_pages()`, `set_reusable_pages()`, and `reusable_page_count()`.
  - `BufferPool::new_page()` pops from `reusable_pages_` before calling `DiskManager::allocate_page()`.
- **`include/tdb/transaction/transaction_manager.hpp`, `src/transaction/transaction_manager.cpp`, `src/database.cpp`, `src/index/bplus_tree.cpp`, `src/query/executor.cpp`**
  - Added `BPlusTree::collect_all_pages()` and `Transaction::pending_free_pages` + `FreePagesCallback`.
  - `exec_drop_table()` collects all heap, overflow, and B+Tree pages; pages are only released to the reusable pool on `commit()` (discarded on `ROLLBACK`).

### 3.2 Overflow Pages (Lifted the ~4 KB Row Size Cap)
- **`include/tdb/transaction/mvcc.hpp`, `include/tdb/storage/slotted_page.hpp`, `src/query/executor.cpp`**
  - Added `MvccHeader::FLAG_OVERFLOW = 0x0004` and `PAGE_FLAG_OVERFLOW = 0x0004`.
  - Payloads >2,048 bytes spill into WAL-logged 4 KB overflow page chains (`[lsn(8)][next_page_id(4)][chunk_len(2)][flags(2)][payload(4080)]`) referenced by an 8-byte inline stub (`total_len(4)`, `first_overflow_page_id(4)`).
  - Handled transparently across `INSERT`, `SELECT` (`SeqScan` & `IndexScan`), `UPDATE`, `DELETE` (in-place `xmax` mark preserving overflow stubs), `VACUUM`, `DROP TABLE`, and ARIES crash recovery.

### 3.3 WAL-Logged `VACUUM` & Backward-Compatible Page Checksums
- **`src/query/executor.cpp`**
  - Wrapped `exec_vacuum()` in a dedicated transaction logging heap page compactions and B+Tree removals to WAL and reclaiming dead overflow pages on commit.
- **`include/tdb/storage/slotted_page.hpp`, `src/storage/slotted_page.cpp`, `src/storage/buffer_pool.cpp`, `src/index/bplus_tree.cpp`**
  - Added `PAGE_FLAG_CHECKSUM = 0x0002` for heap pages (`flags == 0x0003`) and 16-bit folded IEEE CRC32 checksums (excluding mutable LSN bytes `0..7`; `0` = legacy `v1` page).
  - Heap page checksums are updated/verified at the disk I/O boundary (`BufferPool::flush_frame_unlocked` / `fetch_frame`) with zero per-tuple overhead; B+Tree checksums are verified in `parse_node()`.

### 3.4 Physiological B+Tree WAL & WAL Group Commit
- **`include/tdb/transaction/wal_manager.hpp`, `src/transaction/wal_manager.cpp`**
  - Added `LogRecordType::BTREE_INSERT` (11), `BTREE_DELETE` (12), and `ClrAction::UNDO_BTREE_INSERT` (6), `UNDO_BTREE_DELETE` (7).
  - Split WAL append `mutex_` from disk `flush_mutex_` so concurrent transactions keep appending to `log_buffer_` during `fsync`, enabling WAL group commit.
- **`include/tdb/transaction/transaction_manager.hpp`, `src/transaction/transaction_manager.cpp`, `include/tdb/index/bplus_tree.hpp`, `src/index/bplus_tree.cpp`**
  - Added `log_btree_insert()`, `log_btree_delete()`, `write_leaf_physiological()`, and static ARIES redo/undo helpers `BPlusTree::apply_leaf_insert()` / `apply_leaf_delete()`.
  - Reduced non-splitting B+Tree leaf WAL records from ~8.2 KB to ~75 bytes (~100× less WAL write amplification).

---

## 4. Completed Work — Phase 3: SQL Completeness, Data Types & Prepared Statements

### 4.1 Extended Data Types (`BLOB`, `TIMESTAMP`, `DATE`, `JSON`)
- **`include/tdb/common/types.hpp`, `src/common/types.cpp`, `src/common/serializer.cpp`**
  - Added `DataType::BLOB (5)`, `TIMESTAMP (6)`, `DATE (7)`, and `JSON (8)` with `BlobValue`, `TimestampValue` (µs since epoch), `DateValue` (days since epoch), `JsonValue` (RFC 8259 validated), `X'...'` hex literals, and binary serialization.
- **`include/tdb/c_api.h`, `src/c_api.cpp`, `tdb-java/`, `tdb-net/src/lib/`**
  - Bumped `TDB_ABI_VERSION` to `3u` while keeping `tdb_cell_t` 40-byte ABI layout intact.
  - Wired all 4 new types across Java FFM (`CellValue`, `NativeBindings`, `TdbEngine`), binary wire protocol (`DataType`, `WireValue`, `ProtocolCodec`, `TdbServer`), JDBC (`TdbResultSet`, `TdbResultSetMetaData`), and Next.js (`types.ts`, `tdb-wire.ts`).

### 4.2 Parameterized / Prepared Statements (`?` / `$1`)
- **`include/tdb/query/ast.hpp`, `src/query/lexer.cpp`, `src/query/parser.cpp`, `include/tdb/database.hpp`, `src/database.cpp`**
  - Added `ParamExpr`, `Parser::parse_prepared()`, and `Session::prepare()` / `execute_prepared()` / `close_prepared()` with index-scan pushdown on bound parameters.
- **`include/tdb/c_api.h`, `src/c_api.cpp`, `tdb-java/`, `tdb-net/src/lib/tdb-wire.ts`**
  - Added `tdb_session_prepare`, `tdb_session_exec_prepared`, `tdb_session_close_prepared`, FFM bindings, and wire opcodes `PREPARE_STMT (0x0E)`, `EXEC_PREPARED (0x0F)`, `CLOSE_STMT (0x10)`, `STMT_PREPARED (0x89)`, `STMT_CLOSED (0x8A)`.

### 4.3 Joins, Aggregates, Subqueries, CTEs & Core Expressions
- **`include/tdb/query/executor.hpp`, `src/query/executor.cpp`, `src/query/parser.cpp`, `src/common/auth.cpp`**
  - Added `HashJoinExecutor` (auto-selected for equi-joins) and `NestedLoopJoinExecutor` (`INNER`, `LEFT`, `RIGHT`, `CROSS`), table aliases, and qualified column resolution (`TableInfo::resolve_column`).
  - Added `HashAggregateExecutor` (`COUNT`, `COUNT(DISTINCT)`, `SUM`, `AVG`, `MIN`, `MAX`, `GROUP BY`, `HAVING`), `DistinctExecutor`, `MaterializedScanExecutor`, `OFFSET` on `LimitExecutor`, and expression/alias `SortExecutor`.
  - Added `WITH` CTEs, derived tables (`FROM (SELECT ...)`), non-correlated subqueries (`IN`, `EXISTS`, scalar), and expressions (`LIKE`/`ILIKE`, `IN`, `BETWEEN`, `CASE WHEN`, `COALESCE`, `CAST`, `||`, string/math/date/`JSON_EXTRACT` functions).

### 4.4 Schema Evolution, Composite Keys & Constraints
- **`include/tdb/query/catalog.hpp`, `src/query/catalog.cpp`, `src/query/executor.cpp`**
  - Appended backward-compatible `TDB3` catalog metadata tail persisting column `DEFAULT` values, `CHECK` constraints, `FOREIGN KEY` definitions, and composite index column lists.
  - Added `ALTER TABLE` (`ADD`/`DROP`/`RENAME COLUMN`, `RENAME TABLE`), `DROP INDEX` (with B+Tree page reclamation), composite `PRIMARY KEY`/indexes (order-preserving binary key encoding), `CHECK`, `FOREIGN KEY` (`RESTRICT` + `ON DELETE CASCADE`), `ON CONFLICT DO NOTHING / DO UPDATE` (`EXCLUDED`), and `RETURNING` on DML.

---

## 5. Completed Work — Phase 4: Cost-Based Optimizer, External Merge Sort & Streaming Results

### 5.1 `ANALYZE`, `__tdb_stats` & Equi-Depth Histograms
- **`include/tdb/query/statistics.hpp`, `src/query/statistics.cpp`, `include/tdb/query/lexer.hpp`, `src/query/lexer.cpp`, `include/tdb/query/ast.hpp`, `src/query/parser.cpp`, `include/tdb/common/auth.hpp`, `src/common/auth.cpp`**
  - Added `ANALYZE [table_name];` DDL/admin statement (`KW_ANALYZE`, `AnalyzeStmt`, exclusive schema latch, privileged-only authorization).
  - Auto-creates internal system table `__tdb_stats` (`PRIMARY KEY (table_name, column_name)`) storing `row_count`, `page_count`, `null_count`, reservoir-sampled `ndv` (up to 16,384 samples), `min_val`, `max_val`, JSON equi-depth histogram bounds (up to 64 buckets), and `analyzed_at`.
  - Loads persisted stats into in-memory `StatsCatalog` on `Database::open()`, reloads on aborted `ANALYZE` rollback, and erases table stats on `DROP TABLE`.

### 5.2 Cost-Based Optimizer, `IndexOnlyScan`, Index-Order `LIMIT` & DP Join Ordering
- **`include/tdb/query/optimizer.hpp`, `src/query/optimizer.cpp`, `include/tdb/query/executor.hpp`, `src/query/executor.cpp`**
  - Added `Optimizer` with histogram/NDV selectivity estimation (`=`, `!=`, `<`/`<=`/`>`/`>=`, `BETWEEN`, `IN`, `LIKE`/`ILIKE`, `IS NULL`, `AND`/`OR`/`NOT`), `SeqScan`/`IndexScan`/`IndexOnlyScan` costing, and `HashJoin` (with `swap_build_probe` for `INNER` joins) vs `NestedLoopJoin` costing.
  - Added `IndexOnlyScanExecutor` reading keys directly from B+Tree leaves while checking MVCC visibility headers at `RID` without deserializing tuple payloads.
  - Added descending `BPlusTree::range_scan(..., descending)` / `find_rightmost_leaf()` and index-order `ORDER BY ... LIMIT` pushdown on non-null / `IS NOT NULL`-filtered columns, omitting `SortExecutor`.
  - Added exact System-R bitmask DP join ordering over contiguous `INNER`/`CROSS` blocks (2–8 tables; greedy fallback >8 tables), treating `LEFT`/`RIGHT` outer joins as ordering barriers and preserving `SELECT *` column order.
  - Updated `EXPLAIN` to show `[rows=..., cost=...]`, `IndexScan(..., DESC)`, `IndexOnlyScan`, `HashJoin`, and `NestedLoopJoin`.

### 5.3 External Merge Sort (`work_mem` Spill-to-Disk)
- **`include/tdb/common/config.hpp`, `include/tdb/query/executor.hpp`, `src/query/executor.cpp`**
  - Added `Config::work_mem_bytes` (default 4 MiB) and `Config::temp_dir`.
  - Upgraded `SortExecutor` to spill sorted runs to RAII `TempRunFile`s (`*.run.tmp`) and perform stable $k$-way min-heap merges when accumulated bytes exceed `work_mem_bytes`, unconditionally deleting temp run files on EOF, error, early `LIMIT`, or destruction.

### 5.4 Pull-Based Streaming Cursors (C++, C ABI v4, Java FFM, Wire & TS)
- **`include/tdb/database.hpp`, `src/database.cpp`, `include/tdb/c_api.h`, `src/c_api.cpp`**
  - Added `Session::open_cursor()`, `open_cursor_prepared()`, `fetch_cursor()`, `close_cursor()` (`MAX_OPEN_CURSORS = 32`, `catalog_epoch_` DDL invalidation returning `TxAborted`, explicit-txn cleanup, and `shared_ptr<Statement>` lifetime keepalive).
  - Bumped `TDB_ABI_VERSION` to `4u` and added `tdb_cursor_open`, `tdb_cursor_open_prepared`, `tdb_cursor_fetch`, and `tdb_cursor_close`.
- **`tdb-java/` & `tdb-net/src/lib/tdb-wire.ts`**
  - Updated `NativeBindings.EXPECTED_ABI_VERSION = 4` and added `TdbCursor`, `TdbSession.openCursor`/`openCursorPrepared`.
  - Added wire opcodes `QUERY_STREAM (0x11)`, `FETCH_BATCH (0x12)`, `CLOSE_CURSOR (0x13)`, `STREAM_OPENED (0x8B)`, `BATCH_DATA (0x8C)`, `CURSOR_CLOSED (0x8D)` across Java protocol/server and TypeScript wire codec.
  - Enforced a 4 MiB per-frame batch byte cap in `TdbServer` so >16 MiB total result sets stream safely across multiple frames.

---

## 6. Completed Work — Phase 5: Production JDBC Driver & Ecosystem Interoperability

### 6.1 JDBC URL Auth, Database Selection & Properties (`tdb-jdbc`)
- **`TdbDriver.java`, `TdbConnection.java`**
  - Added `ConnectionParams` and `parseConnectionParams()` supporting `jdbc:tdb://<host>[:<port>][/<dbPath>][?key=val...]`, IPv6 hosts, URL-decoded values, `Properties` overriding URL params, and `getPropertyInfo()`.
  - Added `AUTH` and `OPEN_DB` handshake inside `TdbConnection.open(ConnectionParams)` with socket cleanup on error (and `08001` placeholder error when `ssl=true` until Phase 6.1a).

### 6.2 `TdbPreparedStatement`, Batch Execution & `getGeneratedKeys()`
- **`TdbPreparedStatement.java`, `TdbStatement.java`, `TdbConnection.java`**
  - Implemented server-side `PreparedStatement` (`PREPARE_STMT` / `EXEC_PREPARED` / `CLOSE_STMT`) with 1-based setters for all 9 TDB types, bounds/unbound checks (`07009`/`07001`), lazy `BEGIN;` under `autoCommit = false`, and idempotent `close()`.
  - Implemented `addBatch()` / `clearBatch()` / `executeBatch()` (throwing `BatchUpdateException` with partial counts on error) and `RETURN_GENERATED_KEYS` / `getGeneratedKeys()` via `RETURNING *`.

### 6.3 `TdbDatabaseMetaData` & Streamed `TdbResultSet`
- **`TdbDatabaseMetaData.java`, `TdbResultSet.java`, `TdbStatement.java`**
  - Implemented `DatabaseMetaData` backed by `SCHEMA_INFO` (`getCatalogs`, `getSchemas`, `getTableTypes`, `getTables`, `getColumns`, `getPrimaryKeys`, `getIndexInfo`, `getTypeInfo`, and capability flags).
  - Wired `setFetchSize()` / `fetchSize` URL param into `QUERY_STREAM` + `FETCH_BATCH` + best-effort `CLOSE_CURSOR` on early close in `TdbResultSet`.

### 6.4 Optional PostgreSQL Wire Protocol v3 Adapter (`--pg-port`)
- **`PgTypeOid.java`, `PgWireCodec.java`, `PgWireServer.java`, `ServerConfig.java`, `ServerMain.java`, `TdbServer.java`**
  - Added `--pg-port <port>` (disabled when `0`), supporting `SSLRequest` (`'N'`), Startup v3.0, optional cleartext password auth, Simple Query (`'Q'`, incl. `SET client_encoding` and `SELECT version()` probes), Extended Query (`'P'`/`'B'`/`'D'`/`'E'`/`'C'`/`'S'` with error-state skipping until Sync), and Terminate (`'X'`).

---

## 7. Completed Work — Phase 6: End-to-End Security & Deployment Footprint

### 7.1 TLS 1.3 on Binary TCP Wire Protocol
- **`tdb-java/tdb-server/src/main/java/io/tdb/server/TlsContextFactory.java`, `ServerConfig.java`, `ServerMain.java`, `TdbServer.java`**
  - Zero-dependency PEM loader (`java.security` X.509 certificate chain + unencrypted PKCS#8 private key for RSA/EC/Ed25519/Ed448) with leaf certificate validity check at startup.
  - Added `--tls-cert <pem>`, `--tls-key <pkcs8-pem>`, and `--require-tls` (fail-closed validation when cert/key missing). Enforces `TLSv1.3` only on `SSLServerSocket`.
- **`tdb-java/tdb-jdbc/src/main/java/io/tdb/jdbc/TdbConnection.java`, `tdb-net/src/lib/session-pool.ts`**
  - Wired `ssl=true`, `sslTrustStore`, and `sslTrustStorePassword` in `TdbConnection` (enforcing `TLSv1.3`).
  - Wired `TDB_TLS=true`, `TDB_TLS_CA`, and `TDB_TLS_REJECT_UNAUTHORIZED` in Next.js `openTcpSocket()` with `minVersion: "TLSv1.3"`.

### 7.2 Zero-Dependency AES-256-GCM Primitive & Encryption at Rest
- **`include/tdb/common/crypto.hpp`, `src/common/crypto.cpp`**
  - Implemented FIPS-197 AES-256 and NIST SP 800-38D GCM (`aes256_gcm_encrypt` / `aes256_gcm_decrypt`) with constant-time tag verification, plaintext zeroing on failure, and round-key wiping.
- **`include/tdb/common/config.hpp`, `include/tdb/storage/disk_manager.hpp`, `src/storage/disk_manager.cpp`, `src/database.cpp`, `include/tdb/c_api.h`, `src/c_api.cpp`**
  - Added `DB_ENC_MAGIC` (`"TDBE"`), `WAL_ENC_MAGIC` (`"TWE1"`), and `Config::encryption_key`.
  - Encrypted `.db` format: 4,096-byte header (`TDBE`, version 1, AES-256-GCM, PBKDF2-HMAC-SHA256 100k iters, 16-byte salt, encrypted `"TDB_KEY_CHECK"` verification block), and 4,128-byte physical page slots (`[nonce(12)][ct(4096)][tag(16)][reserved(4)]`) with page-ID AAD (`u32_le(p) || "TDBP"`).
  - Encrypted `.wal` format: framed authenticated chunks (`["TWE1"][u32_le len][nonce(12)][ct][tag(16)]`) with file-offset AAD (`u64_le(offset) || "TDBW"`) and torn-tail tolerance.
  - Added `tdb_open_encrypted` C ABI entry point, Java FFM bindings (`NativeBindings.openEncrypted`, `TdbEngine.open(Path, String)`), and `--encryption-key-env <ENV_VAR>` on `ServerMain` and `tdb serve`.

### 7.3 `jlink` Slim Container Images & Native C++23 `tdb serve`
- **`Dockerfile`, `Dockerfile.server`**
  - Added `jlink` minimal Java 25 JRE (`java.base,java.logging,java.sql,java.naming,java.security.jgss,jdk.crypto.ec`) on `ubuntu:24.04` (matching `native-builder` glibc/libstdc++ ABI) in both the combined studio image (`Dockerfile`) and a new headless server-only image (`Dockerfile.server`).
- **`include/tdb/server/wire_server.hpp`, `src/server/wire_server.cpp`, `CMakeLists.txt`, `main.cpp`**
  - Implemented `tdb::server::WireServer` speaking the 7-byte binary wire protocol v1 (`PING`, `QUERY`, `CHECKPOINT`, `CLOSE`, `SCHEMA_INFO`, `PREPARE_STMT`, `EXEC_PREPARED`, `CLOSE_STMT`, `QUERY_STREAM`, `FETCH_BATCH`, `CLOSE_CURSOR`) with 4 MiB streaming batch cap and per-connection `Session`.
  - Added `tdb serve <db_path> [--host] [--port] [--max-connections] [--encryption-key-env]` subcommand in `main.cpp`.

---

## 8. Verification & Benchmarks

- **C++23 (`ctest --test-dir build/release`)**: **84/84 tests passing (100%)**
  - New Phase 1 tests (`tests/integration/mvcc_integration_test.cpp`): `ParallelMultiSessionReadWriteWorkload`, `ReadCommittedLockWaitUnblocksOnCommit`, `SharedReadOnlyOpenAllowsConcurrentReadersAndRejectsWrites`.
  - New Phase 2 tests (`tests/recovery/recovery_test.cpp`): `OverflowTupleInsertUpdateRollbackAndCrashRecovery`, `DropTableReclaimsPagesAndStopsFileGrowth`, `PhysiologicalBTreeWalAndWalLoggedVacuumSurviveCrash`, `DetectsCorruptedHeapPageChecksum`.
  - New Phase 3 tests (`tests/integration/sql_integration_test.cpp`): `Phase3ExtendedDataTypesAndJsonExtract`, `Phase3PreparedStatementsQMarkAndDollar`, `Phase3JoinsAggregatesSubqueriesCtesAndExpressions`, `Phase3AlterTableCompositeKeysConstraintsUpsertReturning`.
  - New Phase 4 tests: `OptimizerTest.*` (4 unit tests in `tests/unit/optimizer_test.cpp`), plus `Phase4AnalyzeStatsAndHistograms`, `Phase4IndexOrderLimitPushdown`, `Phase4DpJoinOrderingAndExplain`, `Phase4ExternalMergeSortSpillsAndCleansUpTempFiles`, and `Phase4StreamingCursorLifecycleAndInvalidation` in `tests/integration/sql_integration_test.cpp`.
  - New Phase 6 tests: `CryptoAuthTest.Aes256GcmNistSp80038dTestCases13To16AndTamperDetection` (`tests/unit/auth_test.cpp`), `CrashRecovery.Phase6EncryptedDbRoundTripCrashRecoveryAndTamperDetection` (`tests/recovery/recovery_test.cpp`), and `SqlIntegration.Phase6NativeWireServerServesConcurrentClients` (`tests/integration/sql_integration_test.cpp`).
- **Java 25 (`mvn -B -f tdb-java/pom.xml clean test`)**: **33/33 tests — BUILD SUCCESS** across all 4 modules (`tdb-native`: 6, `tdb-protocol`: 6, `tdb-server`: 11 incl. `streamingCursorTransfersOver20MiBResultSet` and `PgWireServerTest`, `tdb-jdbc`: 10 incl. `urlParsingPropertyPrecedenceAndDbSelection`, `preparedStatementAllTypesBatchAndGeneratedKeys`, `databaseMetaDataAndStreamedResultSet`, and `tls13EndToEndServerAndJdbcConnection`).
- **Release build (`cmake --build build/release -j 8`)**: succeeded cleanly (ABI v4 `libtdb.dylib` in sync, zero warnings under `-Wall -Wextra -Wpedantic -Wconversion -Wshadow`).
- **Next.js 15 (`tsc --noEmit`)**: **0 type errors**.
- **Debug Benchmark (`./cmake-build-debug/tdb_bench`, 10k rows, 512-frame pool, `sync_on_commit = false`)**:
  - Sequential Inserts: **979 ops/s → 1,579 ops/s (+61%)**; p50 **987.2 µs → 617.2 µs**
  - Indexed Point Lookups: **3,321 ops/s** (p50 298.3 µs)
  - Indexed Range Scans (25 rows): **2,053 ops/s** (p50 465.5 µs)
  - Transactional Point Updates: **2,841 ops/s** (p50 340.8 µs)

---

## 9. Cloud Run Deployment Topology

- **GCP Project:** `vlyxir-96a0b`
- **Cloud Run Service:** `tdb-studio` (`us-central1`, `--max-instances 1`)
- **Latest Deployed Revision:** `tdb-studio-00001-6sq` (`sha256:bfefee094b6d2082b86e720aa33c67fb0f58f2aa5982652773b06b614b86b5c1`, 100% traffic)
- **Service URL:** `https://tdb-studio-1010324864813.us-central1.run.app`
- **Firebase Hosting Site:** `tdb-studio` (`https://tdb-studio.web.app`) rewriting `**` → Cloud Run `tdb-studio` (keeping legacy `tinydb-net` / `tinydb-studio` intact)
- **Container (`Dockerfile`):** Multi-stage build compiling C++23 `libtdb.so`, Java 25 `tdb-server.jar` + minimal `jlink` JRE on `ubuntu:24.04`, and Next.js 15 standalone `tdb-net`, launched together via `docker/entrypoint.sh`. Headless server image available in `Dockerfile.server`.

---

## 10. Completed Work — Phase 7 & Phase 8: Storage Hot-Path & Execution Engine Speed

### Phase 7: Storage & B+Tree Hot-Path Acceleration
- **7.1 Disk-Boundary Checksums & Slice-by-8 CRC32:** Replaced byte-wise CRC32 with `constexpr` Slice-by-8 IEEE 802.3 CRC32 + zero-copy `compute_page_crc32_masked()`; moved B+Tree page checksum verification/updates to the `BufferPool` disk I/O boundary.
- **7.2 In-Place Slotted & Packed Fixed-Width B+Tree Pages:** Added `BTREE_FLAG_PACKED_FIXED` (14 B leaf / 18 B internal) and `BTREE_FLAG_SLOTTED` (zero-alloc `string_view` comparisons + in-page compaction) with legacy v1/v2 read fallback, in-place optimistic leaf insert/delete, stack-buffered physiological WAL, and reusable `RangeIterator` buffers.
- **7.3 Sharded `BufferPool` & `FlatPageTable`:** Partitioned `BufferPool` into up to 16 cache-line-aligned shards with open-addressing `FlatPageTable` (backward-shift deletion), dedicated `reusable_mutex_`, and generation-tagged 8-entry thread-local optimistic read-hit cache.
- **7.4 Zero-Alloc WAL, Group-Commit Linger & `fdatasync`:** Pre-reserved 256 KiB dual WAL buffers with direct tail encoding, configurable `Config::group_commit_linger_us`, and Linux `::fdatasync`.
- **7.5 `VACUUM FULL`:** Added `VACUUM [FULL]` compaction rebuilding live tables/indexes (including `__tdb_users` and `__tdb_stats`, preserving AES-256-GCM encryption) into a compacted temp DB and atomically replacing the file to shrink OS disk usage.

### Phase 8: Query Execution Throughput & Analytical Speed
- **8.1 `Executor::next_into(Tuple&)` & Compiled Plan Cache:** Added buffer-reusing `deserialize_tuple_into()` and `next_into()` overrides across the 6 hot OLTP executors, `CompiledSelectPlan` caching on `Session::PreparedEntry` (invalidated by `catalog_epoch_`), and a 64-entry LRU `ad_hoc_parse_cache_` on `Session`.
- **8.2 Optional `mmap` Read Fast Path:** Added `Config::mmap_size_bytes` with POSIX `mmap` / Win32 `MapViewOfFile` read-only mapping on unencrypted DBs (`memcpy` reads coherent with `pwrite`).
- **8.3 Vectorized `ColumnBatch` Execution:** Added 1,024-row `ColumnBatch` scan (with projection pushdown), typed conjunctive filters, and ungrouped / single-key `GROUP BY` aggregates (`COUNT`/`SUM`/`AVG`/`MIN`/`MAX` with checked `INT64` overflow).
- **Release Benchmark (`./build/release/tdb_bench`, `-O3`, `sync_on_commit = false`):**
  - Sequential Inserts (10k): **17,310 → 297,713 ops/s (17.2×)**
  - Indexed Point Lookups (5k): **37,910 → 322,386 ops/s (8.5×)**
  - Indexed Range Scans (25 rows): **27,053 → 77,768 ops/s (2.9×)**
  - Transactional Point Updates (2k): **30,884 → 108,211 ops/s (3.5×)**
  - Prepared Point Lookups (5k): **221,619 ops/s**
  - 50k Analytical Scan + Filter + `GROUP BY` (Vectorized): **24.16 ms**
- **Verification:** C++23 **92/92** tests passing, Java 25 **33/33** tests passing, Next.js 15 `tsc --noEmit` **0 errors**.

---

## 11. Status

Phases 1–8 in [`implementation_plan.md`](./implementation_plan.md), **Phase 9 (SQL Surface Completeness, ABI v5)**, **Phase 9.5 (Remote Cloud Access & Ecosystem)**, and **Phase 10 (Security Parity, Engine RBAC, FTS5-Lite, Durability Benchmarks, Fuzzing, Hot Backup & WASM)** are **completed**.

---

## 12. Completed Work — Phase 9.5: Remote Cloud Access & Python SDK (`tdb-client 1.1.0`)

- **PATs & SQL-over-HTTPS (`tdb-net/`):** Scoped SHA-256-hashed PAT store (`src/lib/pat-auth.ts`), `/api/tokens` + `/settings/tokens`, and `/api/v1/{health,databases,schema,query,session/close}`.
- **Remote CLI & Local PG Proxy:** `src/cli/remote_client.cpp`, `src/cli/pg_proxy.cpp`, `tdb login`, `tdb connect`, `/connect-remote`, `/disconnect-remote`, and `tdb proxy --listen 127.0.0.1:5433`.
- **Python PEP 249 SDK (`sdk/python/tdb-client/`):** Released `tdb-client 1.1.0` supporting both local `.db` files via C ABI v5 (`open_local`) and remote HTTPS/PAT connections with zero runtime dependencies.
- **`pg_catalog` Emulation (`tdb-java/`):** `PgCatalogEmulator.java` integrated with `PgWireServer.java` for DBeaver, DataGrip, `psql`, and `psycopg`.

---

## 13. Completed Work — Phase 10: Security Parity, Engine RBAC, FTS5-Lite, Benchmarks, Fuzzing, Backup & WASM

- **10.1 Native `tdb serve` Security Parity:** Added `AUTH` (`0x05`), `DB_USER_UPSERT` (`0x0A`), `DB_USER_SWITCH` (`0x0B`), `DB_USER_LIST` (`0x0C`), `is_loopback_host()`, fail-closed `--require-auth` / `--allow-insecure-no-auth`, optional `-DTDB_ENABLE_TLS=ON` OpenSSL TLS 1.3 (`include/tdb/server/wire_server.hpp`, `src/server/wire_server.cpp`, `main.cpp`, `CMakeLists.txt`).
- **10.2 Engine-Enforced PAT RBAC & `allowedTables`:** Added additive `tdb_session_set_scoped_principal` (`include/tdb/c_api.h`, `src/c_api.cpp`), recursive DML subquery checks in `src/common/auth.cpp`, opcode `SESSION_SET_SCOPE` (`0x14` → `0x8E`) across Java FFM/protocol/server and `tdb-net/src/lib/tdb-wire.ts` + `v1-session.ts`, HTTP `403` mapping in `/api/v1/query`, and `Allowed Tables` UI in `tdb-net/src/app/settings/tokens/page.tsx`.
- **10.3 FTS5-Lite:** Upgraded `include/tdb/index/fts_index.hpp` and `src/index/fts_index.cpp` with Porter-lite stemming, English stop words, `prefix*`, `"phrase"`, `-negation`/`NOT`, and per-query cached real corpus BM25 DF/N in `src/query/executor.cpp`; added `tests/unit/fts_test.cpp` and `Phase10FtsStemmingPhrasePrefixNegationAndRealBm25`.
- **10.4 Durability Benchmarks & Fuzz/Crash Suite:** Upgraded `benchmarks/bench_main.cpp` with `--fast`, `--durable`, `--all`, `--json` (measuring single-row durable `35,680/s`, batched durable `298,842/s`, 8T group commit `65,421/s` @ linger=0us / `7,789/s` @ linger=500us, AES-256-GCM inserts `15,377/s`, warm PK lookups `329,176/s`, durable encrypted commits `4,536/s`). Added `tests/recovery/fuzz_crash_test.cpp` (500-op deterministic SQL model checker + 20 plain/encrypted torn-tail WAL crash recovery cases).
- **10.5 Online Hot Backup & Experimental WASM:** Added `Database::backup_to()`, `BACKUP TO '<path>';` (`KW_BACKUP`, `BackupStmt`), `tdb_backup_to()`, `tdb backup` CLI, `#if !defined(__EMSCRIPTEN__)` guards in `src/storage/disk_manager.cpp`, `-DTDB_BUILD_WASM=ON` in `CMakeLists.txt`, and `docs/wasm.md`.
- **10.6 Documentation Refresh:** Updated `USP.md`, `CONTEXT.md`, `upcoming/ROADMAP_TO_10.md`, and `docs/tdb.1`.

# TinyDB — Engineering Context & Session Change Log

> **Last Updated:** 2026-12-26
> **Purpose:** Persistent engineering handoff summarizing the competitive analysis, completed Phase 1–3 engine/server upgrades, verification results, deployment details, and remaining roadmap.

---

## 1. Strategic Positioning & USP (`USP.md`)

A full codebase audit across the C++23 core (`include/`, `src/`), Java 25 FFM/server/JDBC layer (`tinydb-net/`), and Next.js 15 web workbench (`tdb-net/`) was written to [`USP.md`](./USP.md), replacing the outdated single-transaction CLI summary.

- **Core USP Thesis:** A portable, single-file relational database combining PostgreSQL-grade transaction semantics (MVCC + Cahill-style SSI + crash-surviving 2PC + ARIES CLR recovery), built-in zero-dependency RBAC stored inside the `.db` file (`__tinydb_users` + PBKDF2-HMAC-SHA256), and an out-of-the-box Embedded CLI → Virtual-Thread TCP Server / JDBC → Browser Studio + Cloud Sync stack.
- **Master Roadmap:** Stored in [`implementation_plan.md`](./implementation_plan.md) (6 dependency-ordered phases).

---

## 2. Completed Work — Phase 1: Concurrency & Multi-Tenancy

### 2.1 Fine-Grained C++23 Concurrency (Removed Global `Database::mutex_`)
- **`include/tinydb/database.hpp`, `src/database.cpp`**
  - Replaced `Database::mutex_` around `Session::execute()` with per-session `Session::session_mutex_` + `Database::schema_latch_` (`std::shared_mutex`).
  - DML (`SELECT`, `INSERT`, `UPDATE`, `DELETE`) and normal TCL (`BEGIN`, `COMMIT`, `ROLLBACK`, `SAVEPOINT`, `PREPARE TRANSACTION`, `COMMIT PREPARED`) acquire `std::shared_lock(schema_latch_)` and execute concurrently across sessions.
  - DDL (`CREATE/DROP TABLE`, `CREATE INDEX`), `VACUUM`, `CHECKPOINT`, and catalog-touching rollbacks acquire `std::unique_lock(schema_latch_)`.
  - Resolved the `Database::stats()` lock-order hazard by reading `default_session_.in_transaction()` before acquiring `schema_latch_`.
  - Resolved the `LockManager` wait inversion: a session blocking on a tuple `X` lock under `READ COMMITTED` no longer prevents the lock holder from executing `COMMIT`.
- **`include/tinydb/query/catalog.hpp`, `src/query/catalog.cpp`**
  - Added `std::shared_ptr<std::mutex> heap_mutex` on `TableInfo` and `std::shared_ptr<std::shared_mutex> tree_latch` on `IndexInfo` (kept `TableInfo` copyable).
  - Added synchronized catalog helpers: `update_table_heap_pages()`, `update_index_root()`, `get_table_first_heap_page()`, `get_index_root_page()`.
- **`include/tinydb/index/bplus_tree.hpp`, `src/index/bplus_tree.cpp`**
  - Changed `BPlusTree::tree_latch_` to `std::shared_ptr<std::shared_mutex>` so concurrent `open_index_tree()` / `IndexScanExecutor` instances share the exact same index latch.
- **`src/query/executor.cpp`**
  - Guarded heap page allocation/linking with `table->heap_mutex`, wired shared index latches, and added post-`X`-lock tuple re-reads in `UpdateExecutor` and `DeleteExecutor` so `READ COMMITTED` writers never log stale `before_image`s after waiting.

### 2.2 Multi-Database Multiplexing in `TinyDBServer`
- **`tinydb-net/tinydb-server/src/main/java/io/tinydb/server/TinyDBServer.java`**
  - Replaced single `volatile TinyDBEngine engine` with `ConcurrentHashMap<Path, ManagedEngine>` (each `ManagedEngine` owns its own `ReentrantReadWriteLock`, `Set<TinyDBSession>`, `openedMtimeMs`, and `temporary` flag).
  - `OPEN_DB` now detaches **only** the calling `ClientSessionHolder` and binds it to the target `ManagedEngine` without disconnecting or rolling back other clients on different databases.
  - Added `openDatabaseCount()` diagnostic accessor and scoped `SCHEMA_INFO`, `CHECKPOINT`, `SAVE_AS`, and `DB_USER_*` operations to each client's bound `ManagedEngine`.

### 2.3 Cross-Platform & Shared Read-Only `DiskManager`
- **`include/tinydb/common/config.hpp`**
  - Added `bool read_only{false};` to `Config`.
- **`include/tinydb/storage/disk_manager.hpp`, `src/storage/disk_manager.cpp`**
  - Added native Win32 backend (`CreateFileW`, `ReadFile`/`WriteFile` with `OVERLAPPED`, `FlushFileBuffers`, `LockFileEx`) alongside POSIX (`open`, `pread`, `pwrite`, `fsync`, `flock`).
  - Added `read_only` mode using shared file locks (`LOCK_SH | LOCK_NB`), allowing multiple concurrent read-only handles/processes on the same `.db` file while rejecting writes with `ErrorCode::PermissionDenied`.
  - `Database::open()` runs read-only recovery of `max_lsn` / `max_txn_id` without modifying disk; `Database::~Database()` skips checkpoint/WAL deletion on read-only handles.

---

## 3. Completed Work — Phase 2: Storage Engine Hardening & Write Throughput

### 3.1 Persistent Free-Page List & `DROP TABLE` Space Reclamation
- **`include/tinydb/common/config.hpp`, `src/query/catalog.cpp`**
  - Bumped `DB_FORMAT_VERSION` to `2` (`DB_FORMAT_VERSION_V1 = 1` retained for backward-compatible reading).
  - Persisted the reusable free-page list at the tail of Page 0's catalog payload.
- **`include/tinydb/storage/buffer_pool.hpp`, `src/storage/buffer_pool.cpp`**
  - Added `reclaim_pages()`, `snapshot_reusable_pages()`, `set_reusable_pages()`, and `reusable_page_count()`.
  - `BufferPool::new_page()` pops from `reusable_pages_` before calling `DiskManager::allocate_page()`.
- **`include/tinydb/transaction/transaction_manager.hpp`, `src/transaction/transaction_manager.cpp`, `src/database.cpp`, `src/index/bplus_tree.cpp`, `src/query/executor.cpp`**
  - Added `BPlusTree::collect_all_pages()` and `Transaction::pending_free_pages` + `FreePagesCallback`.
  - `exec_drop_table()` collects all heap, overflow, and B+Tree pages; pages are only released to the reusable pool on `commit()` (discarded on `ROLLBACK`).

### 3.2 Overflow Pages (Lifted the ~4 KB Row Size Cap)
- **`include/tinydb/transaction/mvcc.hpp`, `include/tinydb/storage/slotted_page.hpp`, `src/query/executor.cpp`**
  - Added `MvccHeader::FLAG_OVERFLOW = 0x0004` and `PAGE_FLAG_OVERFLOW = 0x0004`.
  - Payloads >2,048 bytes spill into WAL-logged 4 KB overflow page chains (`[lsn(8)][next_page_id(4)][chunk_len(2)][flags(2)][payload(4080)]`) referenced by an 8-byte inline stub (`total_len(4)`, `first_overflow_page_id(4)`).
  - Handled transparently across `INSERT`, `SELECT` (`SeqScan` & `IndexScan`), `UPDATE`, `DELETE` (in-place `xmax` mark preserving overflow stubs), `VACUUM`, `DROP TABLE`, and ARIES crash recovery.

### 3.3 WAL-Logged `VACUUM` & Backward-Compatible Page Checksums
- **`src/query/executor.cpp`**
  - Wrapped `exec_vacuum()` in a dedicated transaction logging heap page compactions and B+Tree removals to WAL and reclaiming dead overflow pages on commit.
- **`include/tinydb/storage/slotted_page.hpp`, `src/storage/slotted_page.cpp`, `src/storage/buffer_pool.cpp`, `src/index/bplus_tree.cpp`**
  - Added `PAGE_FLAG_CHECKSUM = 0x0002` for heap pages (`flags == 0x0003`) and 16-bit folded IEEE CRC32 checksums (excluding mutable LSN bytes `0..7`; `0` = legacy `v1` page).
  - Heap page checksums are updated/verified at the disk I/O boundary (`BufferPool::flush_frame_unlocked` / `fetch_frame`) with zero per-tuple overhead; B+Tree checksums are verified in `parse_node()`.

### 3.4 Physiological B+Tree WAL & WAL Group Commit
- **`include/tinydb/transaction/wal_manager.hpp`, `src/transaction/wal_manager.cpp`**
  - Added `LogRecordType::BTREE_INSERT` (11), `BTREE_DELETE` (12), and `ClrAction::UNDO_BTREE_INSERT` (6), `UNDO_BTREE_DELETE` (7).
  - Split WAL append `mutex_` from disk `flush_mutex_` so concurrent transactions keep appending to `log_buffer_` during `fsync`, enabling WAL group commit.
- **`include/tinydb/transaction/transaction_manager.hpp`, `src/transaction/transaction_manager.cpp`, `include/tinydb/index/bplus_tree.hpp`, `src/index/bplus_tree.cpp`**
  - Added `log_btree_insert()`, `log_btree_delete()`, `write_leaf_physiological()`, and static ARIES redo/undo helpers `BPlusTree::apply_leaf_insert()` / `apply_leaf_delete()`.
  - Reduced non-splitting B+Tree leaf WAL records from ~8.2 KB to ~75 bytes (~100× less WAL write amplification).

---

## 4. Completed Work — Phase 3: SQL Completeness, Data Types & Prepared Statements

### 4.1 Extended Data Types (`BLOB`, `TIMESTAMP`, `DATE`, `JSON`)
- **`include/tinydb/common/types.hpp`, `src/common/types.cpp`, `src/common/serializer.cpp`**
  - Added `DataType::BLOB (5)`, `TIMESTAMP (6)`, `DATE (7)`, and `JSON (8)` with `BlobValue`, `TimestampValue` (µs since epoch), `DateValue` (days since epoch), `JsonValue` (RFC 8259 validated), `X'...'` hex literals, and binary serialization.
- **`include/tinydb/c_api.h`, `src/c_api.cpp`, `tinydb-net/`, `tdb-net/src/lib/`**
  - Bumped `TINYDB_ABI_VERSION` to `3u` while keeping `tinydb_cell_t` 40-byte ABI layout intact.
  - Wired all 4 new types across Java FFM (`CellValue`, `NativeBindings`, `TinyDBEngine`), binary wire protocol (`DataType`, `WireValue`, `ProtocolCodec`, `TinyDBServer`), JDBC (`TinyDBResultSet`, `TinyDBResultSetMetaData`), and Next.js (`types.ts`, `tinydb-wire.ts`).

### 4.2 Parameterized / Prepared Statements (`?` / `$1`)
- **`include/tinydb/query/ast.hpp`, `src/query/lexer.cpp`, `src/query/parser.cpp`, `include/tinydb/database.hpp`, `src/database.cpp`**
  - Added `ParamExpr`, `Parser::parse_prepared()`, and `Session::prepare()` / `execute_prepared()` / `close_prepared()` with index-scan pushdown on bound parameters.
- **`include/tinydb/c_api.h`, `src/c_api.cpp`, `tinydb-net/`, `tdb-net/src/lib/tinydb-wire.ts`**
  - Added `tinydb_session_prepare`, `tinydb_session_exec_prepared`, `tinydb_session_close_prepared`, FFM bindings, and wire opcodes `PREPARE_STMT (0x0E)`, `EXEC_PREPARED (0x0F)`, `CLOSE_STMT (0x10)`, `STMT_PREPARED (0x89)`, `STMT_CLOSED (0x8A)`.

### 4.3 Joins, Aggregates, Subqueries, CTEs & Core Expressions
- **`include/tinydb/query/executor.hpp`, `src/query/executor.cpp`, `src/query/parser.cpp`, `src/common/auth.cpp`**
  - Added `HashJoinExecutor` (auto-selected for equi-joins) and `NestedLoopJoinExecutor` (`INNER`, `LEFT`, `RIGHT`, `CROSS`), table aliases, and qualified column resolution (`TableInfo::resolve_column`).
  - Added `HashAggregateExecutor` (`COUNT`, `COUNT(DISTINCT)`, `SUM`, `AVG`, `MIN`, `MAX`, `GROUP BY`, `HAVING`), `DistinctExecutor`, `MaterializedScanExecutor`, `OFFSET` on `LimitExecutor`, and expression/alias `SortExecutor`.
  - Added `WITH` CTEs, derived tables (`FROM (SELECT ...)`), non-correlated subqueries (`IN`, `EXISTS`, scalar), and expressions (`LIKE`/`ILIKE`, `IN`, `BETWEEN`, `CASE WHEN`, `COALESCE`, `CAST`, `||`, string/math/date/`JSON_EXTRACT` functions).

### 4.4 Schema Evolution, Composite Keys & Constraints
- **`include/tinydb/query/catalog.hpp`, `src/query/catalog.cpp`, `src/query/executor.cpp`**
  - Appended backward-compatible `TDB3` catalog metadata tail persisting column `DEFAULT` values, `CHECK` constraints, `FOREIGN KEY` definitions, and composite index column lists.
  - Added `ALTER TABLE` (`ADD`/`DROP`/`RENAME COLUMN`, `RENAME TABLE`), `DROP INDEX` (with B+Tree page reclamation), composite `PRIMARY KEY`/indexes (order-preserving binary key encoding), `CHECK`, `FOREIGN KEY` (`RESTRICT` + `ON DELETE CASCADE`), `ON CONFLICT DO NOTHING / DO UPDATE` (`EXCLUDED`), and `RETURNING` on DML.

---

## 5. Verification & Benchmarks

- **C++23 (`ctest --test-dir cmake-build-debug`)**: **72/72 tests passing (100%)**
  - New Phase 1 tests (`tests/integration/mvcc_integration_test.cpp`): `ParallelMultiSessionReadWriteWorkload`, `ReadCommittedLockWaitUnblocksOnCommit`, `SharedReadOnlyOpenAllowsConcurrentReadersAndRejectsWrites`.
  - New Phase 2 tests (`tests/recovery/recovery_test.cpp`): `OverflowTupleInsertUpdateRollbackAndCrashRecovery`, `DropTableReclaimsPagesAndStopsFileGrowth`, `PhysiologicalBTreeWalAndWalLoggedVacuumSurviveCrash`, `DetectsCorruptedHeapPageChecksum`.
  - New Phase 3 tests (`tests/integration/sql_integration_test.cpp`): `Phase3ExtendedDataTypesAndJsonExtract`, `Phase3PreparedStatementsQMarkAndDollar`, `Phase3JoinsAggregatesSubqueriesCtesAndExpressions`, `Phase3AlterTableCompositeKeysConstraintsUpsertReturning`.
- **Java 25 (`mvn -B -f tinydb-net/pom.xml test`)**: **27/27 tests — BUILD SUCCESS** across all 4 modules (`tinydb-native`, `tinydb-protocol`, `tinydb-server`, `tinydb-jdbc`), including `concurrentClientsOperateOnDifferentDatabasesSimultaneously` and `phase3PreparedStatementsAndExtendedDataTypesOverWire` in `TinyDBServerTest.java`.
- **Next.js 15 (`tsc --noEmit`)**: **0 type errors**.
- **Debug Benchmark (`./cmake-build-debug/tinydb_bench`, 10k rows, 512-frame pool, `sync_on_commit = false`)**:
  - Sequential Inserts: **979 ops/s → 1,579 ops/s (+61%)**; p50 **987.2 µs → 617.2 µs**
  - Indexed Point Lookups: **3,321 ops/s** (p50 298.3 µs)
  - Indexed Range Scans (25 rows): **2,053 ops/s** (p50 465.5 µs)
  - Transactional Point Updates: **2,841 ops/s** (p50 340.8 µs)

---

## 6. Cloud Run Deployment Topology

- **GCP Project:** `vlyxir-96a0b`
- **Cloud Run Service:** `tinydb-studio` (`us-central1`, `--max-instances 1`)
- **Latest Deployed Revision:** `tinydb-studio-00021-hpv` (`sha256:70456480849ea81dea20261404f176d161a92646c8e62b8386e87c6cf621863c`, 100% traffic)
- **Service URL:** `https://tinydb-studio-1010324864813.us-central1.run.app`
- **Firebase Hosting Site:** `tinydb-net` (`https://tinydb-net.web.app`) rewriting `**` → Cloud Run `tinydb-studio`
- **Container (`Dockerfile`):** Multi-stage build compiling C++23 `libtinydb.so`, Java 25 `tinydb-server.jar`, and Next.js 15 standalone `tdb-net`, launched together via `docker/entrypoint.sh`.

---

## 7. Next Up (Phases 4–6)

See [`implementation_plan.md`](./implementation_plan.md) for full details:
1. **Phase 4:** `ANALYZE` stats + cost-based optimizer, index-order `ORDER BY`, external merge sort, streaming cursors (>16 MiB).
2. **Phase 5:** `TinyDBPreparedStatement`, `TinyDBDatabaseMetaData`, JDBC URL auth, optional PostgreSQL wire v3.
3. **Phase 6:** TLS 1.3 on TCP wire, AES-256-GCM page encryption at rest, `jlink` slim runtime / native `tinydb serve`.

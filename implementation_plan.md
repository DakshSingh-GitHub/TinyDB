# TinyDB Enhancement Plan — Closing Core Gaps & Cementing the USP

This plan addresses all four gap areas identified in [USP.md](./USP.md), ordered by **architectural dependency** so foundational fixes (concurrency, storage format, WAL) land before higher-level features (SQL operators, optimizer, JDBC, security).

---

## Status Overview

| Phase | Focus Area | Primary Outcome | Status |
| :--- | :--- | :--- | :--- |
| **Phase 1** | Concurrency & Multi-Tenancy | Parallel reads/writes in C++, multi-DB `TinyDBServer`, cross-platform `DiskManager` | **Completed** |
| **Phase 2** | Storage Limits & Throughput | >4 KB rows (overflow pages), space reclamation, WAL-safe `VACUUM`, physiological B+Tree WAL & group commit | **Completed** |
| **Phase 3** | SQL & Data Types | `JOIN`, `GROUP BY`/aggregates, `ALTER TABLE`, `FK`, `BLOB`/`TIMESTAMP`/`JSON`, parameterized SQL | **Completed** |
| **Phase 4** | Optimizer & Streaming | `ANALYZE` stats, cost-based plans, index-order `ORDER BY`, external sort, >16 MiB streaming | Pending |
| **Phase 5** | JDBC & Ecosystem | `PreparedStatement`, `DatabaseMetaData`, JDBC auth, optional PostgreSQL wire v3 | Pending |
| **Phase 6** | Security & Footprint | TLS 1.3 on TCP, AES-256-GCM encryption at rest, `jlink` slim image / native `tinydb serve` | Pending |

```mermaid
flowchart LR
    P1["Phase 1: Concurrency & Multi-Tenancy ✅"] --> P2["Phase 2: Storage, Overflow & WAL Speed ✅"]
    P2 --> P3["Phase 3: SQL, Types & Prepared Stmts ✅"]
    P3 --> P4["Phase 4: Cost Optimizer & Streaming"]
    P3 --> P5["Phase 5: Full JDBC & Ecosystem"]
    P1 --> P6["Phase 6: TLS, Encryption & Footprint"]
```

---

## Phase 1: Concurrency & Multi-Tenancy (Completed)

> **Goal:** Stop serializing the entire engine behind a single mutex and allow one `TinyDBServer` to serve multiple `.db` files concurrently.

### 1.1 Remove Coarse `Database::mutex_` Serialization — Done
- **Files:** `include/tinydb/database.hpp`, `src/database.cpp`, `include/tinydb/query/catalog.hpp`, `src/query/catalog.cpp`, `include/tinydb/index/bplus_tree.hpp`, `src/index/bplus_tree.cpp`, `src/query/executor.cpp`
- **Implemented:**
  - Per-session `Session::session_mutex_` guarding session state (`active_txn_`, `isolation_level_`, `principal_`).
  - `std::shared_mutex schema_latch_` on `Database`: DML & normal TCL acquire `shared_lock` (concurrent readers & writers), while DDL, `VACUUM`, `CHECKPOINT`, and catalog-touching rollbacks acquire `unique_lock`.
  - Per-table `heap_mutex` and shareable per-index `tree_latch` (`std::shared_ptr<std::shared_mutex>`), plus post-lock tuple re-reads in `UpdateExecutor`/`DeleteExecutor` for safe concurrent `READ COMMITTED` updates.

### 1.2 Multi-Database Multiplexing in `TinyDBServer` — Done
- **Files:** `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/TinyDBServer.java`
- **Implemented:**
  - Replaced single `volatile TinyDBEngine engine` with `ConcurrentHashMap<Path, ManagedEngine>` (per-DB `ReentrantReadWriteLock` and session set).
  - `OPEN_DB` detaches only the calling `ClientSessionHolder` and binds it to the target `ManagedEngine` without closing other clients' active sessions.

### 1.3 Cross-Platform `DiskManager` & Shared Read-Only File Mode — Done
- **Files:** `include/tinydb/common/config.hpp`, `include/tinydb/storage/disk_manager.hpp`, `src/storage/disk_manager.cpp`
- **Implemented:**
  - Native Win32 (`CreateFileW`/`ReadFile`/`WriteFile`/`OVERLAPPED`/`LockFileEx`/`FlushFileBuffers`) alongside POSIX (`pread`/`pwrite`/`fsync`/`flock`).
  - `Config::read_only = true` opening `.db` with shared locks (`LOCK_SH`), allowing concurrent readers while rejecting mutations with `PermissionDenied`.

---

## Phase 2: Storage Engine Hardening, Space Reclamation & Write Throughput (Completed)

> **Goal:** Remove the 4 KB row cap, stop permanent space leaks, make `VACUUM` crash-safe, and eliminate 8 KB/op B+Tree write amplification.

### 2.1 Free-Page List & Space Reclamation — Done
- **Files:** `include/tinydb/common/config.hpp`, `include/tinydb/storage/buffer_pool.hpp`, `src/storage/buffer_pool.cpp`, `include/tinydb/transaction/transaction_manager.hpp`, `src/transaction/transaction_manager.cpp`, `src/query/catalog.cpp`, `src/index/bplus_tree.cpp`, `src/query/executor.cpp`
- **Implemented:**
  - Bumped `DB_FORMAT_VERSION` to `2` with backward-compatible `v1` reading; persisted reusable free-page list in Page 0 catalog tail.
  - `BufferPool::new_page()` recycles freed pages before extending the file.
  - `DROP TABLE` collects all heap, overflow, and B+Tree pages (`BPlusTree::collect_all_pages()`) and releases them on transaction commit via `Transaction::pending_free_pages`.

### 2.2 Overflow Pages (Lift the ~4 KB Max Row Size Limit) — Done
- **Files:** `include/tinydb/transaction/mvcc.hpp`, `include/tinydb/storage/slotted_page.hpp`, `src/query/executor.cpp`
- **Implemented:**
  - Added `MvccHeader::FLAG_OVERFLOW` and `PAGE_FLAG_OVERFLOW`.
  - Payloads >2,048 bytes transparently spill into WAL-logged 4 KB overflow page chains (`4,080` payload bytes/page) with an 8-byte inline stub (`total_len`, `first_overflow_page_id`), reclaimed on `VACUUM` and `DROP TABLE`.

### 2.3 Crash-Safe WAL-Logged `VACUUM` & Page Checksums — Done
- **Files:** `src/query/executor.cpp`, `include/tinydb/storage/slotted_page.hpp`, `src/storage/slotted_page.cpp`, `src/storage/buffer_pool.cpp`, `src/index/bplus_tree.cpp`
- **Implemented:**
  - `exec_vacuum` runs inside a dedicated WAL-logged transaction.
  - Backward-compatible 16-bit folded IEEE CRC32 checksums verified at disk I/O boundaries for heap pages (`PAGE_FLAG_CHECKSUM`) and B+Tree nodes.

### 2.4 Physiological B+Tree WAL & WAL Group Commit — Done
- **Files:** `include/tinydb/transaction/wal_manager.hpp`, `src/transaction/wal_manager.cpp`, `include/tinydb/transaction/transaction_manager.hpp`, `src/transaction/transaction_manager.cpp`, `include/tinydb/index/bplus_tree.hpp`, `src/index/bplus_tree.cpp`
- **Implemented:**
  - Added `BTREE_INSERT` / `BTREE_DELETE` physiological WAL records and `UNDO_BTREE_INSERT` / `UNDO_BTREE_DELETE` CLRs (~75 B vs ~8.2 KB full-page WAL per non-splitting leaf mutation).
  - Separated WAL append `mutex_` from disk `flush_mutex_` to enable concurrent WAL group commit.

---

## Phase 3: SQL Completeness, Data Types & Parameterized Queries (Completed)

### 3.1 Extended Data Types — Done
- Added `BLOB` (5), `TIMESTAMP` (6), `DATE` (7), and `JSON` (8) across `types.hpp`/`types.cpp` (with RFC 8259 JSON validator, civil-calendar date/timestamp parsers, `X'...'` hex blob literals), `serializer.cpp`, `c_api.h`/`c_api.cpp` (`TINYDB_ABI_VERSION = 3`), Java 25 (`DataType.java`, `WireValue.java`, `ProtocolCodec.java`, `CellValue.java`, `NativeBindings.java`, `TinyDBEngine.java`, `TinyDBServer.java`, `TinyDBResultSet.java`, `TinyDBResultSetMetaData.java`), and TypeScript (`types.ts`, `tinydb-wire.ts`).

### 3.2 Parameterized / Prepared Statements (`?` / `$1`) — Done
- Added `ParamExpr`, `Parser::parse_prepared()`, `Session::prepare()` / `execute_prepared()` / `close_prepared()`, C ABI functions (`tinydb_session_prepare`, `tinydb_session_exec_prepared`, `tinydb_session_close_prepared`), FFM bindings, and wire opcodes (`PREPARE_STMT = 0x0E`, `EXEC_PREPARED = 0x0F`, `CLOSE_STMT = 0x10`, `STMT_PREPARED = 0x89`, `STMT_CLOSED = 0x8A`).

### 3.3 Joins, Aggregates, Subqueries & Core Expressions — Done
- Added `OFFSET`, `LIKE`/`ILIKE`/`NOT LIKE`/`NOT ILIKE`, `IN`/`NOT IN`, `BETWEEN`/`NOT BETWEEN`, `CASE WHEN`, `COALESCE`/`IFNULL`/`NULLIF`, `CAST`, `||` concat, and scalar/date/JSON functions (`LOWER`, `UPPER`, `LENGTH`, `SUBSTR`, `TRIM`, `REPLACE`, `CONCAT`, `LEFT`, `RIGHT`, `INSTR`, `ABS`, `ROUND`, `FLOOR`, `CEIL`, `POWER`, `SQRT`, `MOD`, `NOW`, `CURRENT_DATE`, `JSON_EXTRACT`).
- Added `HashAggregateExecutor` (`COUNT`, `COUNT(DISTINCT)`, `SUM`, `AVG`, `MIN`, `MAX`, `GROUP BY`, `HAVING`) and `DistinctExecutor`.
- Added `HashJoinExecutor` & `NestedLoopJoinExecutor` (`INNER`, `LEFT OUTER`, `RIGHT OUTER`, `CROSS JOIN`, table aliases, qualified column resolution).
- Added non-correlated subqueries (`IN`/`EXISTS`/scalar), derived tables (`FROM (SELECT ...)`), and `WITH` CTEs.

### 3.4 Schema Evolution, Composite Keys & Constraints — Done
- Added `ALTER TABLE` (`ADD`/`DROP`/`RENAME COLUMN`, `RENAME TABLE`) and `DROP INDEX` (with B+Tree page reclamation).
- Added multi-column composite `PRIMARY KEY` and composite B+Tree indexes using order-preserving binary key encoding, persisted via backward-compatible catalog v3 metadata tail (`TDB3`).
- Added `DEFAULT`, `CHECK`, `FOREIGN KEY` (`RESTRICT` and `ON DELETE CASCADE`), `ON CONFLICT DO NOTHING` / `DO UPDATE SET ... EXCLUDED`, and `RETURNING` on `INSERT`/`UPDATE`/`DELETE`.

---

## Phase 4: Cost-Based Optimizer, External Sort & Streaming Results (Pending)

### 4.1 Statistics (`ANALYZE`) & Cost-Based Planner
- `ANALYZE [table]` writing table/column stats & histograms to `__tinydb_stats`.
- Cost-based plan selection (`SeqScan`, `IndexScan`, `IndexOnlyScan`, `HashJoin` vs `NestedLoopJoin`), index-order pushdown for `ORDER BY ... LIMIT`, and DP join ordering.

### 4.2 External Merge Sort & Streaming Wire Cursors
- External merge sort spilling runs to disk past `work_mem`.
- Pull-based cursor C API (`tinydb_cursor_open`/`fetch`/`close`) and chunked `QUERY_STREAM`/`FETCH_BATCH` wire opcodes lifting the 16 MiB single-frame cap.

---

## Phase 5: Production JDBC Driver & Ecosystem Interoperability (Pending)

### 5.1 Complete JDBC 4.3 Essentials
- URL/Properties auth & DB selection (`jdbc:tinydb://host:port/db?user=...&password=...&ssl=true`).
- `TinyDBPreparedStatement`, `TinyDBDatabaseMetaData` (for DBeaver/DataGrip/Flyway/ORMs), `executeBatch()`, `getGeneratedKeys()`, and streamed `TinyDBResultSet`.

### 5.2 Optional PostgreSQL Wire v3 Compatibility
- Optional `--pg-port 5432` adapter unlocking `psql`, Python (`psycopg`), Node (`pg`), Go (`pgx`), Rust (`sqlx`), and ORMs.

---

## Phase 6: End-to-End Security & Deployment Footprint (Pending)

### 6.1 TLS 1.3 on Binary TCP Wire Protocol
- `SSLServerSocket` / `SSLSocket` in `tinydb-net` (`--tls-cert`, `--tls-key`, `--require-tls`) and `node:tls` in `tdb-net/src/lib/session-pool.ts`.

### 6.2 Transparent Page-Level Encryption at Rest (AES-256-GCM)
- Zero-dependency AES-256-GCM page + WAL encryption keyed via PBKDF2-HMAC-SHA256 from `Config::encryption_key`, pairing cryptographically with `__tinydb_users` RBAC.

### 6.3 Deployment Footprint Reduction
- Custom `jlink` minimal Java 25 JRE in `Dockerfile` and split `tinydb-server` vs `tinydb-studio` images; long-term native C++23 `tinydb serve` single-binary mode.

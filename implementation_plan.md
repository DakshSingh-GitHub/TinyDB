# TinyDB v2 Competitive Roadmap — Closing the Throughput, SQL, Ecosystem & Hardening Gaps

> **Baseline (Post-Phases 1–6):** TinyDB already ships a 26.3k LOC zero-dependency C++23 engine (`1.7 MB` `tinydb` binary, `1.5 MB` `libtinydb.dylib`), row-level MVCC + Cahill SSI + 2PC + ARIES CLR recovery, built-in `.db`-embedded RBAC, zero-dependency AES-256-GCM at rest, TLS 1.3, cost-based optimizer + histograms + DP join ordering, external merge sort, streaming cursors, JDBC driver, optional PG wire v3, and the Next.js 15 web studio (`tinydb-studio`).
>
> **Measured Release Baseline (`./build/release/tinydb_bench`, `-O3`, `sync_on_commit = false`):**
> - Sequential Inserts (10k batched): **17,310 ops/s** (p50 `55.0 µs`, p99 `112.2 µs`)
> - Indexed Point Lookups (5k): **37,910 ops/s** (p50 `25.9 µs`, p99 `34.4 µs`)
> - Indexed Range Scans (25 rows): **27,053 ops/s** (p50 `34.9 µs`, p99 `46.5 µs`)
> - Transactional Point Updates (2k): **30,884 ops/s** (p50 `31.0 µs`, p99 `81.8 µs`)
>
> **Goal of This Plan (Phases 7–12):** Close the **5–15× OLTP throughput gap** against SQLite/LMDB/H2, eliminate the **remaining SQL/JDBC/native-server gaps**, add **multi-process + replication + WASM portability**, and **battle-test** the engine to production reliability.

---

## Status Overview

| Phase | Focus Area | Primary Outcome & Target Metrics | Status |
| :--- | :--- | :--- | :--- |
| **Phase 7** | Storage & B+Tree Hot-Path Speed | Disk-boundary B+Tree CRC32 + Slice-by-8 CRC32, in-place slotted/packed B+Tree, sharded `BufferPool`, zero-alloc WAL + `fdatasync`, `VACUUM FULL` truncation (**Measured: 183k–297k/s inserts, 287k–340k/s lookups**) | Done |
| **Phase 8** | Execution Engine & Read Acceleration | Buffer-reusing `next_into(Tuple&)`, compiled `PreparedStatement` plan cache, optional `mmap` read path, 1,024-row vectorized `ColumnBatch` execution (**Measured: 322k/s lookups, 221k/s prepared, 24.16 ms 50k agg**) | Done |
| **Phase 9** | Remaining SQL Surface Completeness | `UNION`/`INTERSECT`/`EXCEPT`, `VIEW`s, Window Functions (`OVER`), correlated subqueries, `AUTO_INCREMENT`/sequences, `NUMERIC`/`UUID`, `TRIGGER`s, Full-Text Search | Pending |
| **Phase 10** | Native Server Parity, Cloud Run & JDBC | Auth + TLS 1.3 + multi-DB + PG wire in 1.7 MB native `tinydb serve`, Cloud Run security wiring, JDBC 4.3 compliance + ORM/BI test matrix | Pending |
| **Phase 11** | Multi-Process, Replication & Edge Portability | Shared-memory WAL index (multi-process readers/writer), streaming WAL replication / read replicas, WASM + OPFS browser build, thin Python/Go/Rust/Node SDKs | Pending |
| **Phase 12** | Production Hardening & Fuzzing | Hermitage SSI suite, deterministic crash-matrix fault injection, `libFuzzer` + ASan/UBSan/TSan CI, SQL Logic Test (SLT) conformance | Pending |

```mermaid
flowchart LR
    P7["Phase 7: Storage & B+Tree Speed (5-8x)"] --> P8["Phase 8: Vectorized Exec & mmap"]
    P7 --> P9["Phase 9: Remaining SQL Surface"]
    P8 --> P10["Phase 10: Native Server & JDBC 4.3"]
    P7 --> P11["Phase 11: Multi-Proc, Replication & WASM"]
    P9 --> P12["Phase 12: Fuzzing, Crash-Matrix & SLT"]
    P10 --> P12
    P11 --> P12
```

---

## Phase 7: Storage & B+Tree Hot-Path Acceleration (5×–8× OLTP Speedup)

> **Why First:** Profiling shows **40–55% of point-lookup CPU time** is spent doing 4 KB `memcpy` + byte-by-byte CRC32 on B+Tree pages *already in RAM*, and another **30–40%** is spent heap-allocating and linearly deserializing `BPlusTree::Node` vectors on every single key access. Fixing the storage/index hot path unlocks massive gains across every query type.

---

### Sub-Task 7.1: Disk-Boundary B+Tree Checksums & Hardware / Slice-by-8 CRC32

#### 1. Target Files & Exact Changes
- **Modify:**
  - `src/common/serializer.cpp` — accelerate `compute_crc32(std::span<const std::byte>)`:
    - Add slice-by-8 IEEE CRC32 lookup table (`8 × 256` `uint32_t` constexpr table) for portable 6–8× speedup on all CPUs, plus optional ARM64 `__crc32cd` / x86-64 PCLMULQDQ fast path where supported (preserving exact IEEE 802.3 polynomial `0xEDB88320` for 100% on-disk compatibility with existing `.db` and `.wal` files).
  - `src/index/bplus_tree.cpp` — remove per-access 4 KB `tmp` copy + `compute_crc32()` inside `parse_node()`, `write_node()`, and `write_leaf_physiological()`.
  - `src/storage/buffer_pool.cpp` — generalize disk-boundary checksum hooks in `fetch_frame()` and `flush_frame_unlocked()` so **both** heap pages (`PAGE_FLAG_CHECKSUM`) and B+Tree pages (`is_leaf ∈ {0, 1}` + page-type tag) verify CRC32 **once on disk read** and recompute CRC32 **once on disk flush**.

#### 2. Invariants & Verification
- **Zero format break:** Existing `.db` files with B+Tree checksums at bytes `30..31` remain 100% readable and tamper-checked on disk read.
- **Verification:**
  - Existing `BPlusTree.RejectsCorruptNodeHeaders` & `CrashRecovery.DetectsCorruptedHeapPageChecksum` continue passing.
  - Benchmark `Indexed Point Lookups` drops from ~25.9 µs to **~12–15 µs** immediately.

---

### Sub-Task 7.2: In-Place Slotted B+Tree Pages (Eliminate `parse_node` / `write_node`)

#### 1. Target Files & Exact Signatures
- **Modify:**
  - `include/tinydb/index/bplus_tree.hpp`, `src/index/bplus_tree.cpp`
  - `include/tinydb/common/config.hpp` — bump `DB_FORMAT_VERSION` to `3` (keep backward-compatible v1/v2 reader for legacy sequential B+Tree pages).

#### 2. On-Disk In-Place B+Tree Page Layout (`4096` bytes)
```
[Header: 32 B]
  lsn(8) | page_id(4) | parent_pid(4) | next_pid(4) | prev_pid(4)
  flags_and_is_leaf(2) | key_count(2) | key_type(1) | is_unique(1) | checksum(2)
[Slot Offset Array (grows downward from byte 32): key_count × 2 B (u16_le)]
  For fixed-width INT64/DOUBLE/TIMESTAMP/DATE unique/non-unique keys:
    Packed contiguous array: [key (8 B)][rid (6 B)] = 14 B/entry (~288 entries/4KB leaf)
    Binary search runs directly over raw memory with zero indirection and zero heap allocation.
  For variable-width VARCHAR/BLOB/composite keys:
    Slot array stores sorted u16 offsets pointing into payload region growing upward from PAGE_SIZE.
    Binary search compares key bytes in-place via std::string_view / std::span without allocating std::string.
```

#### 3. Algorithms & Invariants
- **`find()` / `find_all()` / `RangeIterator::next()`:** Hold `ReadPageGuard` directly; binary-search raw bytes in-place; zero `std::vector` or `std::string` allocations during tree traversal.
- **Leaf `insert()` / `remove()` (non-splitting):** Shift slot offsets with `std::memmove` and append entry at `free_space_end` (compact only when fragmented), then emit the existing ~75 B physiological WAL record (`BTREE_INSERT` / `BTREE_DELETE`).
- **Splits / Merges:** Only materialize split halves directly between two `WritePageGuard` buffers.

#### 4. Verification Criteria
- All existing B+Tree, MVCC, recovery, and SQL tests pass (including composite keys and descending range scans).
- Release `tinydb_bench` targets:
  - **Point Lookups:** `>= 100,000 ops/s` (p50 `< 10 µs`)
  - **Sequential Inserts:** `>= 60,000 ops/s` (p50 `< 16 µs`)

---

### Sub-Task 7.3: Sharded `BufferPool`, Flat Hash Map & Hot-Page Fast Path

#### 1. Target Files & Exact Changes
- **Modify:**
  - `include/tinydb/storage/buffer_pool.hpp`, `src/storage/buffer_pool.cpp`
  - `include/tinydb/storage/arc_replacer.hpp`, `src/storage/arc_replacer.cpp`

#### 2. Architecture
- **16-Shard Partitioning:** Partition frames into `kNumShards = 16` (or `min(16, pool_size / 8)`) independent shards indexed by `hash(page_id) & (kNumShards - 1)`. Each shard owns its own `std::mutex`, open-addressing flat hash map (`PageID -> FrameID`, linear probing with tombstones, zero per-entry heap nodes), and local ARC/Clock replacer.
- **Lock-Free Pin Fast Path:** Keep an atomic `PageID` tag + `pin_count` on each frame so a tiny thread-local 8-entry cache (storing hot root/catalog/upper B+Tree `(PageID, FrameID)` pairs) can optimistically `fetch_add` pin and verify `frame.page_id == target` without touching any shard mutex on read hits!
- **Wait-Free Eviction I/O:** Never hold a shard mutex during `DiskManager::read_page()` / `write_page()` (already partially decoupled; ensure full lock release across I/O in every shard).

#### 3. Verification Criteria
- Add 8-thread concurrent read/write scalability benchmark in `benchmarks/bench_main.cpp` showing near-linear read scaling across cores (vs. single-mutex contention).

---

### Sub-Task 7.4: Zero-Allocation WAL Encoding, Group-Commit Linger & `fdatasync`

#### 1. Target Files & Exact Changes
- **Modify:**
  - `include/tinydb/transaction/wal_manager.hpp`, `src/transaction/wal_manager.cpp`
  - `include/tinydb/common/config.hpp` — add `uint32_t group_commit_linger_us{0};` and `std::size_t wal_prealloc_bytes{4 * 1024 * 1024};`.
  - `src/storage/disk_manager.cpp` — use `::fdatasync(fd)` on Linux (when file size unchanged) and pre-allocate circular WAL segments to avoid per-commit filesystem metadata journal updates.

#### 2. Algorithms
- **Direct Buffer Encoding:** Replace `encode_record()`'s per-record `std::vector<std::byte>` heap allocation with direct serialization into `log_buffer_` (pre-reserved to `256 KiB`, double-buffered swap on flush).
- **Group-Commit Linger:** When `sync_on_commit = true` and `group_commit_linger_us > 0`, a thread entering `flush_to()` when another flush is in progress waits on a `std::condition_variable` until its `target_lsn <= flushed_lsn_`, batching N concurrent commits into **1 `pwrite()` + 1 `fdatasync()`**.

#### 3. Verification Criteria
- Add durable (`sync_on_commit = true`) 8-thread commit throughput benchmark verifying >= 5× higher durable TPS under group commit.

---

### Sub-Task 7.5: `VACUUM FULL` OS File Truncation & Configurable `PAGE_SIZE`

#### 1. Target Files & Exact Changes
- **Modify:**
  - `include/tinydb/query/lexer.hpp`, `src/query/lexer.cpp`, `include/tinydb/query/ast.hpp`, `src/query/parser.cpp` — parse `VACUUM [FULL] [table_name];`.
  - `src/storage/disk_manager.hpp`, `src/storage/disk_manager.cpp` — add `truncate_db(PageID new_num_pages)` (handles both plaintext `new_num_pages * PAGE_SIZE` and encrypted `4096 + new_num_pages * 4128`).
  - `src/query/executor.cpp` — `VACUUM FULL` rewrites live tables/indexes densely into a temporary `.db.compact` file (preserving `__tinydb_users`, `__tinydb_stats`, encryption key, and catalog), checkpoints, and atomically replaces the database file so OS disk size actually shrinks.
  - `include/tinydb/common/config.hpp` — support configurable page size (`4096`, `8192`, or `16384` bytes stored in Page 0 / `TDBE` header) for larger B+Tree fanout on analytical/large-row workloads.

---

## Phase 8: Query Execution Throughput & Analytical Speed

> **Goal:** Eliminate per-row heap allocations and SQL re-parsing overhead in OLTP, add optional `mmap` reads, and introduce 1,024-row vectorized batch execution for scans, filters, joins, and aggregations.

---

### Sub-Task 8.1: Reusable `Tuple` Buffer & Compiled `PreparedStatement` Plan Cache

#### 1. Target Files & Exact Changes
- **Modify:**
  - `include/tinydb/query/executor.hpp`, `src/query/executor.cpp`:
    - Add `virtual Result<bool> next_into(Tuple& out)` on `Executor` (defaulting to `next()`, overridden in `SeqScanExecutor`, `IndexScanExecutor`, `IndexOnlyScanExecutor`, `FilterExecutor`, `ProjectExecutor`, `LimitExecutor`) so single-row and scan loops reuse **one** pre-allocated `Tuple` buffer instead of `malloc`/`free` per row.
    - Add `CompiledPlan` struct cached inside `Session::PreparedStmtEntry` (storing `catalog_epoch_`, resolved `TableInfo` pointer, `ScanPlanChoice`, pre-resolved column indices, and `BPlusTree` metadata) so `execute_prepared()` skips `Optimizer::choose_scan()` and column-name string lookups whenever `catalog_epoch_` hasn't changed.
  - `include/tinydb/database.hpp`, `src/database.cpp`:
    - Add an optional 64-entry LRU `PlanCache` on `Session` keyed by SQL string for ad-hoc repeated queries (invalidated automatically on `catalog_epoch_` bump).
  - `benchmarks/bench_main.cpp`:
    - Report **both** ad-hoc SQL and `PreparedStatement` benchmark suites side-by-side.

#### 2. Verification Criteria
- Prepared point lookups reach **150,000–300,000 ops/s** (`3–6 µs` p50) in Release mode.

---

### Sub-Task 8.2: Optional `mmap` Read-Only / Unencrypted Fast Path

#### 1. Target Files & Exact Changes
- **Modify:**
  - `include/tinydb/common/config.hpp` — add `std::size_t mmap_size_bytes{0};` (0 = disabled, e.g. `256 MiB` opt-in like SQLite `PRAGMA mmap_size`).
  - `include/tinydb/storage/disk_manager.hpp`, `src/storage/disk_manager.cpp` — when `!encrypted_ && mmap_size_bytes > 0`, maintain a read-only `mmap` window (`PROT_READ, MAP_SHARED` on POSIX / `MapViewOfFile` on Windows) resized on page allocation; `read_page()` serves offsets `< mapped_bytes_` via direct `memcpy` (zero `pread()` syscall), while writes still go through `pwrite()` + `fsync()` for full crash safety.

---

### Sub-Task 8.3: Vectorized / Columnar Batch Execution (`ColumnBatch`)

#### 1. Target Files & Exact Signatures
- **Create:**
  - `include/tinydb/query/vectorized.hpp`, `src/query/vectorized.cpp`
- **Modify:**
  - `src/query/executor.cpp` — dispatch full-table scans, `WHERE` numeric/string filters, `HashAggregateExecutor`, and `HashJoinExecutor` through `VectorizedPipeline` when eligible (no correlated subqueries / side effects).

```cpp
// include/tinydb/query/vectorized.hpp
namespace tinydb::query {

inline constexpr std::size_t VECTOR_BATCH_SIZE = 1024;

struct ColumnVector {
    DataType type{DataType::NULL_TYPE};
    std::vector<uint8_t> validity; // 1 = non-null, 0 = null
    std::vector<int64_t> int_data; // INT64, TIMESTAMP, DATE, BOOL
    std::vector<double> dbl_data;
    std::vector<std::string_view> str_views; // backed by batch arena
};

struct SelectionVector {
    std::array<uint16_t, VECTOR_BATCH_SIZE> indices{};
    uint16_t count{0};
};

struct ColumnBatch {
    std::vector<ColumnVector> columns;
    SelectionVector sel;
    std::vector<std::byte> string_arena;
};

} // namespace tinydb::query
```

#### 2. Verification Criteria
- Add 100k-row `SELECT SUM(score), AVG(score) FROM bench WHERE score > 5000 GROUP BY ...` benchmark in `benchmarks/bench_main.cpp`, targeting **5×–15×** faster scan/aggregate throughput vs. row-at-a-time Volcano execution.

---

## Phase 9: Closing the Remaining SQL Surface Gaps

> **Goal:** Eliminate the remaining SQL omissions that break real-world application queries, migrations, and BI tools.

---

### Sub-Task 9.1: Set Operations (`UNION [ALL]`, `INTERSECT`, `EXCEPT`) & `VIEW`s

- **Files:** `include/tinydb/query/lexer.hpp`, `ast.hpp`, `parser.hpp`, `catalog.hpp`, `executor.hpp`, and corresponding `.cpp` files + `src/c_api.cpp` (`tinydb_schema_json` `"views":[...]`).
- **Scope:**
  - Parse and execute `SELECT ... UNION [ALL] SELECT ...`, `INTERSECT`, `EXCEPT` via `SetOpExecutor` (hash-based dedup/intersection/difference, verifying matching column counts and compatible types).
  - Parse `CREATE [OR REPLACE] VIEW <name> AS <select_stmt>;` and `DROP VIEW [IF EXISTS] <name>;`.
  - Persist view definitions in catalog metadata tail (`TDB4` backward-compatible tag), expand views as derived tables in `QueryEngine`, and populate `"views"` in `tinydb_schema_json` + `TinyDBDatabaseMetaData.getTables(..., {"VIEW"})`.

---

### Sub-Task 9.2: Window Functions (`OVER (...)`)

- **Files:** `include/tinydb/query/lexer.hpp`, `ast.hpp`, `parser.hpp`, `executor.hpp`, `src/query/executor.cpp`.
- **Scope:**
  - Parse `func(...) OVER ([PARTITION BY expr, ...] [ORDER BY expr [ASC|DESC], ...])`.
  - Implement `WindowExecutor`: partitions input rows, sorts each partition (spilling to external sort if > `work_mem_bytes`), and computes `ROW_NUMBER()`, `RANK()`, `DENSE_RANK()`, `LAG(expr, offset, default)`, `LEAD(expr, offset, default)`, `FIRST_VALUE`, `LAST_VALUE`, plus running `COUNT`/`SUM`/`AVG`/`MIN`/`MAX`.

---

### Sub-Task 9.3: Correlated Subqueries & `AUTO_INCREMENT` / `SERIAL` / Sequences

- **Files:** `include/tinydb/query/ast.hpp`, `parser.cpp`, `catalog.hpp`, `catalog.cpp`, `executor.cpp`.
- **Scope:**
  - Pass an `OuterRowContext` chain into `evaluate_expr()` and `SubqueryEvaluator` so `WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id)` and correlated scalar subqueries resolve outer table aliases cleanly (with automatic decorrelation to `SemiJoin`/`LeftJoin` in `Optimizer` for simple equi-correlated `EXISTS`/`IN`).
  - Support `INT PRIMARY KEY AUTO_INCREMENT` / `SERIAL` column attribute persisted in catalog (`next_auto_inc_id`), atomically allocated and WAL-logged on `INSERT` when omitted or `NULL`, and returned cleanly by JDBC `getGeneratedKeys()`.

---

### Sub-Task 9.4: `NUMERIC(p, s)` Decimal, `UUID`, `TRIGGER`s & Full-Text Search (`FTS`)

- **Files:** `types.hpp/.cpp`, `serializer.cpp`, `c_api.h/.cpp` (`TINYDB_ABI_VERSION = 5`), `tinydb-net/` wire/JDBC, `tdb-net/`, `catalog.hpp/.cpp`, `executor.cpp`, new `include/tinydb/index/fts_index.hpp`.
- **Scope:**
  - **`NUMERIC(p, s)` (tag 9):** 128-bit scaled integer (`__int128` / `{int64_t hi, uint64_t lo}` + `uint8_t scale`) for exact financial/currency arithmetic with zero floating-point rounding drift.
  - **`UUID` (tag 10):** Fixed 16-byte binary representation with RFC 4122 canonical string parsing/formatting and `GEN_RANDOM_UUID()`.
  - **`TRIGGER`s:** `CREATE TRIGGER <name> BEFORE|AFTER INSERT|UPDATE|DELETE ON <table> FOR EACH ROW ...` + `DROP TRIGGER` persisted in catalog.
  - **Full-Text Search (`FTS`):** `CREATE FULLTEXT INDEX <name> ON <table> (<col>)` backed by an inverted token table + BM25 scoring exposed via `MATCH(col, 'query')`.

---

## Phase 10: Native `tinydb serve` Parity, Cloud Run Hardening & JDBC 4.3 Compliance

> **Goal:** Make the **1.7 MB native C++23 `tinydb serve` binary** a complete production server (eliminating the need for Java in headless deployments), wire Phase 6 security into Cloud Run, and bring `tinydb-jdbc` to full ORM/BI compatibility.

---

### Sub-Task 10.1: Native C++23 `tinydb serve` Full Feature Parity

- **Files:** `include/tinydb/server/wire_server.hpp`, `src/server/wire_server.cpp`, new `src/server/pg_wire_server.cpp`, `CMakeLists.txt`, `main.cpp`.
- **Scope:**
  - **RBAC `AUTH` opcodes (`0x05`, `0x0A`, `0x0B`, `0x0C`, `0x0D`) & Multi-DB Multiplexing (`0x06`, `0x07`, `0x08`):** Match Java `TinyDBServer` 1-for-1 using C++ `auth::verify_master_user()` / `Session::authenticate()` and a `std::unordered_map<std::filesystem::path, std::shared_ptr<Database>>` registry.
  - **Optional TLS 1.3 in C++ (`-DTINYDB_ENABLE_TLS=ON`):** Optional CMake link against system OpenSSL 3 / BoringSSL (`--tls-cert`, `--tls-key`, `--require-tls`) while keeping the default zero-dependency build (`OFF`) intact.
  - **Native C++ PostgreSQL Wire v3 Listener (`--pg-port`):** Port `PgWireServer` into C++ so `tinydb serve my.db --pg-port 5432` serves `psql`, `psycopg`, `pg`, `pgx`, and `sqlx` from a single 1.7 MB binary!
  - **Ultra-Slim Native Container (`Dockerfile.native`):** `FROM scratch` / `distroless/cc` containing only the static `tinydb` binary (~3–5 MB total container image!).

---

### Sub-Task 10.2: Cloud Run Runtime Security & Observability Wiring

- **Files:** `docker/entrypoint.sh`, `Dockerfile`, `tdb-net/src/app/api/health/route.ts`.
- **Scope:**
  - Support optional `TINYDB_ENCRYPTION_KEY` (mounted from GCP Secret Manager) forwarded via `--encryption-key-env TINYDB_ENCRYPTION_KEY` in `entrypoint.sh`.
  - Support optional internal loopback TLS (`TINYDB_TLS=true`) with ephemeral startup self-signed cert/key when enabled.
  - Add lightweight `/api/health` endpoint checking both Next.js and a `PING` frame against `127.0.0.1:9090` for deterministic Cloud Run startup/liveness probes.

---

### Sub-Task 10.3: JDBC 4.3 Compliance & ORM / BI Tool Certification

- **Files:** `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/*`, `tinydb-net/tinydb-jdbc/src/test/java/io/tinydb/jdbc/*`.
- **Scope:**
  - Implement remaining JDBC 4.3 methods needed by Hibernate, Spring Data JPA, Flyway, Liquibase, DBeaver, and DataGrip (`getBigDecimal`, `getObject(idx, Class<T>)`, `getBlob`/`setBlob`, `setCharacterStream`, `getImportedKeys`/`getExportedKeys` for FKs, `getVersionColumns`, `ResultSet.TYPE_SCROLL_INSENSITIVE`, `Statement.setMaxRows`, `Connection.isValid(timeout)` via `PING`).
  - Add automated integration test suite running **Flyway migrations** + **HikariCP connection pooling** + **jOOQ / JDBC metadata inspection** against `TinyDBServer`.

---

## Phase 11: Multi-Process Sharing, Replication / HA & Edge Portability

> **Goal:** Match LibSQL/Turso, SQLite WAL, and DuckDB on deployment versatility: multi-process local file access, high-availability read replicas, in-browser WASM execution, and idiomatic language SDKs.

---

### Sub-Task 11.1: Multi-Process Shared-Memory WAL Index (`.db-shm`)

- **Files:** `include/tinydb/storage/shm_wal_index.hpp`, `src/storage/shm_wal_index.cpp`, `src/storage/disk_manager.cpp`, `src/transaction/wal_manager.cpp`.
- **Scope:**
  - Replace exclusive single-process `flock(LOCK_EX)` on `.db` with SQLite-WAL-style fine-grained byte-range locks + a memory-mapped `.db-shm` hash index (`(PageID -> latest WAL frame offset)`) and read-mark slots (`min_active_reader_lsn`).
  - Enables **multiple independent OS processes** (e.g., CLI + app server + cron job) to read concurrently while one writer appends to WAL without blocking readers.

---

### Sub-Task 11.2: Streaming WAL Replication & Read Replicas

- **Files:** `include/tinydb/replication/wal_shipper.hpp`, `src/replication/wal_shipper.cpp`, `src/server/wire_server.cpp`.
- **Scope:**
  - Add wire opcodes `REPL_SUBSCRIBE (0x14)` (starting from `last_applied_lsn`) and `REPL_WAL_CHUNK (0x8E)` streaming committed WAL frames from a primary `tinydb serve` to one or more read-only replica nodes.
  - Replicas apply received physiological/page WAL frames in-order and serve read-only `SELECT` traffic with sub-millisecond replication lag (and optional synchronous commit quorum `synchronous_replicas >= 1`).
  - Foundation for future Raft consensus leader election without changing storage format.

---

### Sub-Task 11.3: WebAssembly (`wasm32` + OPFS) & Thin Multi-Language SDKs

- **Files:** `CMakeLists.txt` (Emscripten toolchain target `tinydb_wasm`), `tdb-net/src/lib/wasm-engine.ts`, `sdk/python/`, `sdk/node/`, `sdk/go/`, `sdk/rust/`.
- **Scope:**
  - Compile `tinydb_core` + `c_api.cpp` with Emscripten (`-sWASM=1`) backed by an OPFS (Origin Private File System) `DiskManager` backend so `tdb-net` can run **100% locally offline in the browser** with zero backend server!
  - Publish thin, zero-dependency C-ABI wrappers over `libtinydb` (Python `ctypes`/`cffi`, Node `napi`/FFI, Go `cgo`, Rust `tinydb-sys`), complementing the PG wire v3 driver path.

---

## Phase 12: Production Battle-Testing, Fuzzing & Isolation Certification

> **Goal:** Close the trust gap against SQLite and Postgres through automated adversarial testing, deterministic crash injection, and industry-standard SQL/isolation test suites.

---

### Sub-Task 12.1: Hermitage MVCC & SSI Isolation Certification Suite

- **Create:** `tests/integration/hermitage_isolation_test.cpp`
- **Scope:** Port Martin Kleppmann's **Hermitage** anomaly suite (`G0`, `G1a`, `G1b`, `G1c`, `P4`, `G-single`, `G2-item`, `G2`) across `READ COMMITTED`, `REPEATABLE READ`, and `SERIALIZABLE`, verifying every expected pass/abort contract under concurrent threads.

---

### Sub-Task 12.2: Deterministic Crash-Matrix & Power-Loss Fault Injection

- **Modify:** `include/tinydb/storage/disk_manager.hpp`, `src/storage/disk_manager.cpp`
- **Create:** `tests/recovery/crash_matrix_test.cpp`
- **Scope:**
  - Add a test-only `FaultInjector` hook in `DiskManager` simulating: torn page writes, torn WAL tail writes, dropped non-fsynced writes on crash, ENOSPC disk-full errors, and bit-flips across encrypted & plaintext DBs.
  - Run a deterministic matrix crashing at **every single I/O point** (`k = 1..N`) during mixed `INSERT`/`UPDATE`/`DELETE`/`SPLIT`/`VACUUM`/`2PC`/`DROP TABLE` workloads and asserting 100% invariant preservation (`BPlusTree` structural integrity + exact committed-set visibility) after recovery.

---

### Sub-Task 12.3: Continuous Fuzzing (`libFuzzer` + Sanitizers) & SQL Logic Test (SLT)

- **Create:** `tests/fuzz/sql_fuzzer.cpp`, `tests/fuzz/wire_fuzzer.cpp`, `tests/fuzz/storage_fuzzer.cpp`, `.github/workflows/ci.yml`
- **Scope:**
  - **SQL Fuzzer:** Grammar-aware + mutation fuzzing feeding arbitrary SQL into `Parser` + `Database::execute()` under ASan + UBSan (zero crashes, zero leaks, zero UB).
  - **Wire Protocol Fuzzer:** Feeds malformed/truncated frames into `WireServer` and `PgWireServer` decoders.
  - **Storage / Recovery Fuzzer:** Mutates `.db` and `.wal` bytes to guarantee `DiskManager`/`BPlusTree`/`SlottedPage`/`WALManager` always return `ErrorCode::CorruptPage` instead of crashing or reading out of bounds.
  - **Differential Oracle (SLT):** Run a subset of SQLite's **SQL Logic Test (SLT)** corpus against both TinyDB and SQLite in CI, comparing exact result sets to catch subtle SQL semantic bugs automatically.

---

## Success Targets (When TinyDB Truly Competes)

| Dimension | Current (Post-Phase 6) | Target (Post-Phase 12) |
| :--- | :--- | :--- |
| **Point Lookups (Release)** | 37,910 ops/s (25.9 µs) | **200,000+ ops/s (<5 µs)** |
| **Batched Inserts (Release)** | 17,310 ops/s (55.0 µs) | **100,000+ ops/s (<10 µs)** |
| **Range Scans / Aggregates** | 27,053 ops/s (row-at-a-time) | **150,000+ ops/s (vectorized)** |
| **Headless Server Container** | ~120 MB (`ubuntu` + `jlink` JRE) | **~5 MB** (`scratch` + static `tinydb serve`) |
| **SQL Coverage** | Core OLTP (no views/windows/UNION/DECIMAL) | **Full OLTP + Views + Windows + UNION + NUMERIC + FTS** |
| **Deployment Modes** | Single-process + Java/C++ TCP | **Multi-process WAL + Streaming Replicas + Browser WASM** |
| **Verification & Trust** | 117 unit/integration tests | **Hermitage + Crash-Matrix + Fuzzing (ASan/UBSan/TSan) + SLT Oracle** |

# TinyDB — Unique Selling Proposition (USP) & Competitive Analysis

> **Last Updated:** 2026-12-26 (Post-Phase 9, ABI v5)
> **Codebase Audit Basis:** Grounded directly in the current TinyDB repository across all three layers:
> 1. **C++23 Core Engine** (`include/tinydb/`, `src/`, `main.cpp`, `tinydb serve`, `libtinydb` C ABI v5)
> 2. **TinyDB-Net Server, PG Wire & JDBC Layer** (`tinydb-net/`: Java 25 FFM bridge, multi-DB virtual-thread TCP server with TLS 1.3, optional PostgreSQL wire v3 adapter, JDBC driver, `jlink` slim JRE)
> 3. **Tdb Net Web Studio** (`tdb-net/`: Next.js 15 / React 19 workbench, CLI-parity terminal, Firebase Auth + Cloud Storage `.db` sync, deployed to Cloud Run revision `tinydb-studio-00027-zqt` / `https://tinydb-net.web.app`)

---

## 1. Executive Summary: TinyDB's Real USP

Phases 1–9 transformed TinyDB from a single-table educational engine into a **fast, encrypted, single-file relational database** with full client/server networking, JDBC, optional PostgreSQL wire compatibility, vectorized analytics, and built-in full-text search:

> **Core USP Thesis:**
> **TinyDB is a portable, single-file relational database combining PostgreSQL-grade transaction semantics (MVCC + true SSI + crash-surviving 2PC), built-in zero-dependency RBAC + AES-256-GCM encryption inside the `.db` file, HTAP speed (340k batched inserts/s, 359k PK lookups/s, vectorized `ColumnBatch` aggregates), and a seamless Embedded CLI → Headless `tinydb serve` / Java 25 TLS 1.3 Server / JDBC / PG Wire → Browser Studio + Cloud Sync stack.**

### The Four Pillars That Set TinyDB Apart

1. **Self-Contained Encrypted `.db` Files With Built-In Role-Based Access Control (RBAC)**
   - Unlike SQLite, DuckDB, or LMDB—which have no built-in user authentication or table-level permissions—TinyDB embeds per-database users, PBKDF2-HMAC-SHA256 password hashes (`100,000` iterations), roles (`admin`, `editor`, `viewer`), and **table-level allowlists** directly inside the `.db` file (`__tinydb_users`), backed by a zero-dependency C++23 crypto module (`src/common/crypto.cpp`) and a device/parent superuser tier (`master.auth`).
   - Built-in FIPS-197 / NIST SP 800-38D **AES-256-GCM** encryption at rest (`TDBE` `.db` slots and `TWE1` authenticated `.wal` chunks) protects those credentials and data even when `.db` files leave the host machine—no SQLCipher or paid SEE license required.
   - Clean close auto-checkpoints and removes empty `.db.wal` files; reopen recovers `max_lsn` and `max_txn_id` directly from heap pages for **100% single-file portability**.

2. **PostgreSQL-Class Transaction & Concurrency Semantics**
   - Row-level **MVCC version chains** (`MvccHeader`: `xmin`/`xmax`/`prev_version_rid`), explicit `READ COMMITTED` / `REPEATABLE READ` / `SERIALIZABLE` isolation, **Cahill-style Serializable Snapshot Isolation (SSI)** with `SIREAD` locks catching write skew, **Two-Phase Commit (2PC)** (`PREPARE TRANSACTION` / `COMMIT PREPARED` / `ROLLBACK PREPARED`) surviving crash recovery, nested **`SAVEPOINT`s**, hierarchical Intent Lock Manager (`IS`/`IX`/`S`/`SIX`/`X`) with **Wait-For Graph deadlock detection**, and **ARIES 3-phase CLR recovery**.
   - Fine-grained concurrency (`Database::schema_latch_` + per-session `session_mutex_`, shared B+ Tree latches, `TableInfo::heap_mutex`) lets readers and DML writers run truly in parallel (**154,805 ops/s** across 8 concurrent threads).

3. **Modern High-Speed Hybrid Storage & Execution Engine (Zero External Deps)**
   - **Storage:** 4 KB slotted heap pages with overflow page chains (no 4 KB row cap), persistent free-page list (`DB_FORMAT_VERSION = 2`), WAL-logged `VACUUM` + file-shrinking `VACUUM FULL`, disk-boundary Slice-by-8 CRC32 page checksums, in-place `PACKED_FIXED` (14 B leaf / 18 B internal) and `SLOTTED` B+ Trees, ~75 B physiological leaf WAL records, dual 256 KiB group-commit WAL buffers (`fdatasync`), and a **16-shard `BufferPool`** (`ARC` default + `Clock`, open-addressing `FlatPageTable`, 8-entry thread-local read cache, optional POSIX/Win32 `mmap`).
   - **Execution:** Cost-based optimizer (`ANALYZE` + `__tinydb_stats` equi-depth histograms, System-R DP join ordering, `IndexOnlyScan`, descending index-order `LIMIT`), `work_mem` external merge sort, compiled plan cache + 64-entry LRU parse cache, zero-copy `next_into()` OLTP executors, and a **1,024-row vectorized `ColumnBatch`** fast path (`25.18 ms` for 50k scan+filter+`GROUP BY`).

4. **Zero-Ops Full-Stack Developer Experience (CLI + Native/JVM Server + JDBC + PG Wire + Web Studio)**
   - Exception-free C++23 core (`std::expected<T, Error>`) → layout-verified C ABI (`TINYDB_ABI_VERSION = 5`) → zero-JNI **Java 25 FFM** → multi-DB virtual-thread server (`ConcurrentHashMap<Path, ManagedEngine>`, **TLS 1.3**, `jlink` slim JRE) + **full JDBC driver** + optional **PostgreSQL wire v3** (`--pg-port`) + headless zero-JVM C++23 **`tinydb serve`** → first-party **Next.js 15 web studio (`tdb-net`)** with CLI parity, Google Sign-In, and Cloud Storage `.db` sync.

---

## 2. Competitive Landscape Matrix (Post-Phase 9)

| Capability | **TinyDB** (Post-Phase 9) | **SQLite** | **LibSQL / Turso** | **DuckDB** | **H2** | **PocketBase** | **RocksDB / LMDB** |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Primary Engine Language** | C++23 (0 ext deps) | C89 (0 ext deps) | C + Rust | C++11/17 | Java | Go + SQLite | C++ / C |
| **Storage Model** | 4KB Slotted + Overflow + B+Tree | B-Tree (row) | B-Tree (SQLite) | Columnar (OLAP) | MVStore (B-Tree) | SQLite | LSM-Tree / CoW B+Tree |
| **Single-File `.db` Portability** | **Yes** (WAL auto-cleaned) | **Yes** | Yes / Remote | **Yes** | Yes (`.mv.db`) | Dir (`pb_data`) | Dir / 2 files |
| **Buffer Pool Eviction** | **16-Shard ARC** + Clock + TLS cache | LRU | LRU | Custom columnar | LIRS | SQLite LRU | Block cache / `mmap` |
| **MVCC Row Versioning** | **Yes** (`xmin`/`xmax` chains) | No (page WAL) | No (SQLite WAL) | Yes (HyPer MVCC) | Yes (MVStore) | No (SQLite) | Snapshots (KV) |
| **Serializable Snapshot Isolation (SSI)** | **Yes** (`SIREAD` + rw-cycle) | No | No | No (SI only) | No | No | No |
| **Two-Phase Commit (2PC)** | **Yes** (crash-surviving) | No | No | No | Yes (XA) | No | WriteBatch / No |
| **Savepoints & Intent Locks / WFG** | **Yes** | Savepoints only | Savepoints only | No | Savepoints only | Savepoints only | No |
| **Crash Recovery** | **ARIES 3-phase** (CLRs + Slice-by-8 CRC32) | Rollback / WAL | WAL / Raft | WAL | MVStore chunks | SQLite WAL | WAL / CoW |
| **Built-In DB Users & Table RBAC** | **Yes** (`__tinydb_users`, PBKDF2-SHA256) | **No** | Token/HTTP auth | **No** | SQL GRANT | App/Admin API | **No** |
| **Encryption at Rest / TLS** | **Yes** (AES-256-GCM + TLS 1.3) | Paid SEE / SQLCipher | Yes | Yes | AES + TLS | App-level HTTPS | Custom |
| **SQL Surface** | **Rich** (JOIN, CTE, Views, Windows, Triggers, FTS, 11 types) | **Very High** | **Very High** | **Very High** | **High** | Very High (SQLite) | None (KV only) |
| **Prepared Statements & Cost Optimizer** | **Yes** (`?`/`$1`, histograms, DP joins, `IndexOnlyScan`) | **Yes** | **Yes** | **Yes** (world-class OLAP) | **Yes** | Yes (SQLite) | N/A |
| **Vectorized Analytics Path** | **Yes** (1,024-row `ColumnBatch`) | No | No | **Yes** (native) | No | No | No |
| **Full-Text Search** | **Yes** (BM25 `FULLTEXT` index) | FTS5 ext | FTS5 ext | Ext | Lucene/native | FTS5 | No |
| **Multi-Core Parallel Execution** | **Yes** (`schema_latch_` + 16-shard pool) | Concurrent readers | Concurrent readers | **Yes** | Yes | Concurrent readers | Yes |
| **Multi-Process File Access** | **Shared RO** (`LOCK_SH`); RW via server | **Yes** | Yes / Server | RO shared / 1 writer | Mixed mode | Single process | LMDB: Yes |
| **Embedded + Client/Server** | **Both** (C++ / `tinydb serve` / Java 25) | Embedded only | Embedded + HTTP/WS | Embedded (+ Flight) | **Both** | Server-only | Embedded only |
| **JDBC / PG Wire Compatibility** | **Full JDBC** + optional **PG wire v3** | 3rd-party JNI | HTTP/JDBC | JNI JDBC | Full JDBC | No | No |
| **Built-In Web Studio & Cloud Sync** | **Yes** (`tdb-net` + GCS sync) | No | Cloud dashboard | Local UI ext | Legacy console | Admin UI | No |
| **OS Support** | **macOS / Linux / Windows** | All (+ mobile, WASM) | All | All (+ WASM) | Any JVM | All | All |
| **Replication / HA** | **No** (single-node) | Via Litestream/LiteFS | **Yes** (Raft/edge) | No | Clustering | No | Custom |
| **Release Throughput (Apple Silicon)** | **340k ins/s · 359k PK/s** (`sync=false`) | ~50k–300k+ ins/s | Similar to SQLite | OLAP-optimized | Moderate | SQLite-bound | Very High KV |

---

## 3. All Major Upgrades Completed (Phases 1–9)

1. **Phase 1 — Fine-Grained Concurrency, Multi-DB Server & Win32/RO `DiskManager`**: Removed global `Database::mutex_`, added `ConcurrentHashMap<Path, ManagedEngine>` in `TinyDBServer`, native Win32 backend, and shared read-only (`LOCK_SH`) opens.
2. **Phase 2 — Storage Hardening & Write Throughput**: `DB_FORMAT_VERSION = 2` persistent free-page list, overflow page chains (>2 KB spill), WAL-logged `VACUUM`, page checksums, ~75 B physiological B+ Tree WAL (down from ~8.2 KB), and split append/flush group commit.
3. **Phase 3 — SQL Completeness & Extended Types**: Added `BLOB`, `TIMESTAMP`, `DATE`, `JSON`, `?`/`$1` prepared statements, `HashJoin`/`NestedLoopJoin` (`INNER`/`LEFT`/`RIGHT`/`CROSS`), `GROUP BY`/`HAVING`/`DISTINCT`, `WITH` CTEs, subqueries, `ALTER TABLE`, `DROP INDEX`, composite keys, `CHECK`, `FOREIGN KEY` (`ON DELETE CASCADE`), `ON CONFLICT`, and `RETURNING`.
4. **Phase 4 — Cost-Based Optimizer, External Sort & Streaming**: `ANALYZE` + `__tinydb_stats` equi-depth histograms, System-R DP join ordering, `IndexOnlyScan`, descending index-order `LIMIT`, `work_mem` external merge sort, and 4 MiB streaming cursors across C ABI / FFM / wire / TS.
5. **Phase 5 — Full JDBC & PG Wire v3**: URL auth/properties, `TinyDBPreparedStatement` + batch + `getGeneratedKeys()`, `TinyDBDatabaseMetaData`, streamed `ResultSet`, and optional `--pg-port` PostgreSQL wire protocol v3 adapter.
6. **Phase 6 — End-to-End Security & Slim Deployment**: TLS 1.3 across server/JDBC/`tdb-net`, zero-dep FIPS-197/SP 800-38D AES-256-GCM at rest (`TDBE`/`TWE1`), `jlink` minimal Java 25 JRE, and headless zero-JVM C++23 `tinydb serve`.
7. **Phase 7 — Storage & B+ Tree Hot-Path Acceleration**: Slice-by-8 CRC32 at disk I/O boundary, in-place `PACKED_FIXED` (14 B leaf / 18 B internal) and `SLOTTED` B+ Tree pages, 16-shard cache-line-aligned `BufferPool` with `FlatPageTable` + 8-entry TLS read cache, dual 256 KiB WAL buffers + `fdatasync`, and `VACUUM FULL`.
8. **Phase 8 — Execution Throughput & Vectorized Path**: Zero-copy `next_into()` executors, compiled plan cache + 64-entry LRU parse cache, optional `mmap` read fast path, and 1,024-row vectorized `ColumnBatch` scan/filter/`GROUP BY`.
9. **Phase 9 — Full SQL Surface (ABI v5)**: `UNION`/`INTERSECT`/`EXCEPT` (`ALL`), persistent `VIEW`s (`TDB4`), window functions (`ROW_NUMBER`, `RANK`, `DENSE_RANK`, `LAG`/`LEAD`, `FIRST_VALUE`/`LAST_VALUE`, running aggs), correlated subqueries, `AUTO_INCREMENT`/`SERIAL`, 128-bit `NUMERIC(p, s)`, RFC 4122 `UUID` + `GEN_RANDOM_UUID()`, row-level `TRIGGER`s (`BEFORE`/`AFTER`), and BM25 `FULLTEXT` search (`MATCH()`).

---

## 4. Measured Release Benchmarks (`./build/release/tinydb_bench`)

Apple Silicon, Release `-O3`, 512-frame `BufferPool`, `sync_on_commit = false`:

| Workload | Ops | Throughput | p50 | p99 |
| :--- | ---: | ---: | ---: | ---: |
| Sequential Inserts (10k rows, batched) | 10,000 | **340,184 ops/s** | 2.0 µs | 20.2 µs |
| Indexed Point Lookups (PK B+ Tree) | 5,000 | **359,077 ops/s** | 2.6 µs | 4.2 µs |
| Indexed Range Scans (25-row windows) | 1,000 | **80,559 ops/s** | 11.8 µs | 19.7 µs |
| Transactional Point Updates | 2,000 | **127,073 ops/s** | 7.4 µs | 25.6 µs |
| Prepared Inserts (10k rows, batched) | 10,000 | **225,943 ops/s** | 3.5 µs | 21.2 µs |
| Prepared Point Lookups (PK B+ Tree) | 5,000 | **232,398 ops/s** | 4.1 µs | 5.8 µs |
| Prepared Range Scans (25-row windows) | 1,000 | **72,606 ops/s** | 13.4 µs | 21.2 µs |
| Prepared Point Updates | 2,000 | **81,020 ops/s** | 11.8 µs | 34.7 µs |
| **Concurrent Reads (8 threads)** | 16,000 | **154,805 ops/s** | — | — |
| **50k Vec. Scan + Filter + `GROUP BY`** | 50,000 | **25.18 ms** | — | — |

Verification suite: **99/99 C++ tests**, **33/33 Java Maven tests**, **0 Next.js TypeScript errors**.

---

## 5. Strategic Positioning: The 3 Strongest Wedges

1. **"SQLCipher + Postgres-Lite in One File" (Security & Compliance)**
   A single portable `.db` file carrying AES-256-GCM encryption, PBKDF2 table-scoped RBAC, SSI/2PC, and exact 128-bit `NUMERIC(p, s)`—ideal for edge appliances, desktop software, regulated data packs, and shareable team databases.
2. **"Embedded-to-Server Zero-Ops Database" (Developer Experience)**
   Start locally with `./tinydb`, flip directly to headless `./tinydb serve` or TLS 1.3 `tinydb-server` (plus `--pg-port` PG wire v3 and JDBC), or open straight in the cloud-synced **Tdb Net** browser studio—no rewrite or migration between dev, server, and GUI.
3. **"Modern Transparent C++23 + Java 25 FFM HTAP Engine" (Technical Edge)**
   Zero external C++ dependencies, sub-3 µs PK lookups, 340k batched inserts/s, 1,024-row vectorized aggregates, zero-JNI Java 25 FFM bindings, and built-in inspectability (`/explain`, `.stats`, ARC, ARIES, `VACUUM FULL`).

---

## 6. Honest Remaining Gaps vs. Established Competitors

1. **Battle-testing & fuzzing:** 99 C++ + 33 Java tests cover the core well, but cannot yet match SQLite's or DuckDB's decades of continuous SQL fuzzing, power-loss crash injection, and SLT differential test suites.
2. **Durability benchmarks (`sync_on_commit = true`):** Current published numbers measure engine throughput with `sync_on_commit = false`; adding `fsync`-enabled group-commit benchmarks will make comparisons against PostgreSQL and SQLite WAL airtight.
3. **Broader driver & tool ecosystem:** Outside Java (JDBC) and `tdb-net`, adoption depends on expanding PG wire v3 compatibility (e.g., DBeaver, DataGrip, `psql`, Prisma, `psycopg`, `pgx`) and/or adding native Python/Node/Go clients.
4. **Replication, HA & hot backup:** No streaming WAL replication, online `BACKUP TO`, or Raft/leader-follower failover (where LibSQL/Turso and rqlite excel).
5. **Multi-process RW sharing & WASM/mobile:** Multi-process concurrent *reads* work (`LOCK_SH`), but concurrent multi-process *writes* require `tinydb serve` / `tinydb-server`, and there is no WASM or iOS/Android target yet.

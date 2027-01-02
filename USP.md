# TDB — Unique Selling Proposition (USP) & Competitive Analysis

> **Last Updated:** 2027-01-02 (Post-Phase 10, ABI v5)
> **Codebase Audit Basis:** Grounded directly in the current TDB repository across all four layers:
> 1. **C++23 Core Engine** (`include/tdb/`, `src/`, `main.cpp`, `tdb serve`, `tdb backup`, `libtdb` C ABI v5, experimental `-DTDB_BUILD_WASM=ON`)
> 2. **TDB-Net Server, PG Wire & JDBC Layer** (`tdb-java/`: Java 25 FFM bridge, multi-DB virtual-thread TCP server with TLS 1.3, `SESSION_SET_SCOPE` RBAC delegation, `PgCatalogEmulator` + PostgreSQL wire v3 adapter, JDBC driver, `jlink` slim JRE)
> 3. **Tdb Net Web Studio & HTTPS API** (`tdb-net/`: Next.js 15 / React 19 workbench, PAT-authenticated `/api/v1/*` SQL-over-HTTPS API, Firebase Auth + Cloud Storage `.db` sync, deployed to `https://tdb-studio.web.app`)
> 4. **Python PEP 249 SDK** (`sdk/python/tdb-client/`: `tdb-client 1.1.0`, zero runtime dependencies, supports **both** local `.db` files via C ABI v5 and remote HTTPS/PAT connections)

---

## 1. Executive Summary: TDB's Real USP

Phases 1–10 transformed TDB from a single-table educational engine into a **fast, encrypted, single-file relational database** with end-to-end security parity, engine-enforced RBAC across CLI/Server/HTTPS, FTS5-lite search, online hot backup, and a complete local-to-cloud developer ecosystem:

> **Core USP Thesis:**
> **TDB is a portable, single-file relational database combining PostgreSQL-grade transaction semantics (MVCC + true SSI + crash-surviving 2PC), built-in zero-dependency RBAC + AES-256-GCM encryption inside the `.db` file, HTAP speed (~300k batched inserts/s, ~313k PK lookups/s, vectorized `ColumnBatch` aggregates), and a seamless Local File / Python / CLI → `tdb serve` / Java 25 TLS 1.3 Server / JDBC / PG Wire → Browser Studio + Cloud HTTPS/PAT stack.**

### The Four Pillars That Set TDB Apart

1. **Self-Contained Encrypted `.db` Files With Built-In Role-Based Access Control (RBAC)**
   - Unlike SQLite, DuckDB, or LMDB—which have no built-in user authentication or table-level permissions—TDB embeds per-database users, PBKDF2-HMAC-SHA256 password hashes (`100,000` iterations), roles (`admin`, `editor`, `viewer`), and **table-level allowlists** directly inside the `.db` file (`__tinydb_users`), backed by zero-dependency C++23 crypto (`src/common/crypto.cpp`) and a device/parent superuser tier (`master.auth`).
   - Built-in FIPS-197 / NIST SP 800-38D **AES-256-GCM** encryption at rest (`TDBE` `.db` slots and `TWE1` authenticated `.wal` chunks) protects credentials and data even when `.db` files leave the host machine—no SQLCipher or paid SEE license required.
   - Remote Personal Access Tokens (PATs) push role + `allowedTables` directly into the C++23 AST authorizer (`SESSION_SET_SCOPE` opcode `0x14` → `tdb_session_set_scoped_principal`), closing subquery/CTE/DML bypasses.
   - Clean close auto-checkpoints and removes empty `.db.wal` files; `BACKUP TO '<path>';` and `tdb backup` produce consistent standalone `.db` snapshots atomically.

2. **PostgreSQL-Class Transaction & Concurrency Semantics**
   - Row-level **MVCC version chains** (`MvccHeader`: `xmin`/`xmax`/`prev_version_rid`), explicit `READ COMMITTED` / `REPEATABLE READ` / `SERIALIZABLE` isolation, **Cahill-style Serializable Snapshot Isolation (SSI)** with `SIREAD` locks catching write skew, **Two-Phase Commit (2PC)** surviving crash recovery, nested **`SAVEPOINT`s**, hierarchical Intent Lock Manager with **Wait-For Graph deadlock detection**, and **ARIES 3-phase CLR recovery** verified by deterministic SQL fuzzing and torn-WAL crash tests.
   - Fine-grained concurrency (`schema_latch_` + per-session `session_mutex_`, shared B+ Tree latches, `TableInfo::heap_mutex`) lets readers and DML writers run truly in parallel (**156,679 ops/s** across 8 concurrent threads).

3. **Modern High-Speed Hybrid Storage, Search & Execution Engine (Zero External Deps)**
   - **Storage:** 4 KB slotted heap pages with overflow chains (no 4 KB row cap), persistent free-page list (`DB_FORMAT_VERSION = 2`), WAL-logged `VACUUM` + file-shrinking `VACUUM FULL`, disk-boundary Slice-by-8 CRC32 checksums, in-place `PACKED_FIXED` / `SLOTTED` B+ Trees, ~75 B physiological leaf WAL records, dual 256 KiB group-commit WAL buffers (`fdatasync`), and a **16-shard `BufferPool`** (`ARC` default + `Clock`, `FlatPageTable`, 8-entry TLS read cache, optional `mmap`).
   - **Execution & Search:** Cost-based optimizer (`ANALYZE` + `__tinydb_stats` equi-depth histograms, System-R DP join ordering, `IndexOnlyScan`, descending index-order `LIMIT`), `work_mem` external merge sort, compiled plan cache + 64-entry LRU parse cache, zero-copy `next_into()` OLTP executors, **1,024-row vectorized `ColumnBatch`** fast path (**24.97 ms** for 50k scan+filter+`GROUP BY`), and **FTS5-lite** full-text search (Porter-lite stemming, stop words, `prefix*`, `"phrase"`, `-negation`, real corpus BM25 DF/N).

4. **Zero-Ops Full-Stack Developer Experience (Local → Server → PG Wire → Cloud HTTPS)**
   - Exception-free C++23 core (`std::expected<T, Error>`) → layout-verified C ABI v5 → zero-JNI **Java 25 FFM** → multi-DB virtual-thread server (**TLS 1.3**, `jlink` slim JRE) + **full JDBC driver** + **PostgreSQL wire v3** (`PgCatalogEmulator` for DBeaver/DataGrip/`psql`) + headless zero-JVM C++23 **`tdb serve`** (`AUTH`, `DB_USER_*`, fail-closed non-loopback, optional `-DTDB_ENABLE_TLS=ON` TLS 1.3) → **Next.js 15 web studio (`tdb-net`)** + PAT HTTPS API (`/api/v1/*`) + `tdb login`/`connect`/`proxy` → zero-dependency **Python PEP 249 SDK (`tdb-client 1.1.0`)** for both local `.db` and remote HTTPS.

---

## 2. Competitive Landscape Matrix (Post-Phase 10)

| Capability | **TDB** (Post-Phase 10) | **SQLite** | **LibSQL / Turso** | **DuckDB** | **H2** | **PocketBase** | **RocksDB / LMDB** |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Primary Engine Language** | C++23 (0 ext deps) | C89 (0 ext deps) | C + Rust | C++11/17 | Java | Go + SQLite | C++ / C |
| **Single-File `.db` Portability** | **Yes** (`BACKUP TO`, WAL cleaned) | **Yes** | Yes / Remote | **Yes** | Yes (`.mv.db`) | Dir (`pb_data`) | Dir / 2 files |
| **Buffer Pool Eviction** | **16-Shard ARC** + Clock + TLS cache | LRU | LRU | Custom columnar | LIRS | SQLite LRU | Block cache / `mmap` |
| **MVCC / SSI / 2PC / ARIES** | **Yes (all 4)** | No (WAL only) | No (WAL only) | MVCC (no SSI/2PC) | MVCC + XA | No (SQLite) | Snapshots (KV) |
| **Built-In DB Users & Table RBAC** | **Yes** (`__tinydb_users` + PAT engine scope) | **No** | Token/HTTP auth | **No** | SQL GRANT | App/Admin API | **No** |
| **Encryption at Rest / TLS 1.3** | **Yes** (AES-256-GCM + TLS 1.3) | Paid SEE / SQLCipher | Yes | Yes | AES + TLS | App-level HTTPS | Custom |
| **SQL Surface** | **Rich** (JOIN, CTE, Views, Windows, Triggers, 11 types) | **Very High** | **Very High** | **Very High** | **High** | Very High (SQLite) | None (KV only) |
| **Vectorized Analytics Path** | **Yes** (1,024-row `ColumnBatch`) | No | No | **Yes** (native) | No | No | No |
| **Full-Text Search** | **FTS5-lite** (stem, stop, prefix, phrase, `-not`, BM25) | FTS5 ext | FTS5 ext | Ext | Lucene/native | FTS5 | No |
| **Python / JDBC / PG Wire** | **Local+Remote PEP 249, JDBC, PG v3 + `pg_catalog`** | stdlib `sqlite3` | HTTP/SDK | Native Python | Full JDBC | HTTP SDK | Bindings |
| **Embedded + Server + Cloud HTTPS** | **All 3** (CLI, `tdb serve`, Java 25, `/api/v1/*`) | Embedded only | Embedded + HTTP/WS | Embedded (+ Flight) | Embedded + Server | Server-only | Embedded only |
| **Built-In Web Studio & Cloud Sync** | **Yes** (`tdb-net` + GCS sync) | No | Cloud dashboard | Local UI ext | Legacy console | Admin UI | No |
| **WASM Support** | **Experimental** (`-DTDB_BUILD_WASM=ON`) | Official | Official | Official | No (JVM) | No | Partial |
| **Replication / HA** | **No** (single-node; `BACKUP TO`) | Litestream/LiteFS | **Yes** (Raft/edge) | No | Clustering | No | Custom |

---

## 3. Major Upgrades Completed (Phases 9.5 & 10)

### Phase 9.5 — Remote Cloud Access & Developer Ecosystem
- **PATs + SQL-over-HTTPS API:** `tdb-net/src/lib/pat-auth.ts`, `/api/tokens`, `/settings/tokens`, `/api/v1/{health,databases,schema,query,session/close}`.
- **Remote CLI & Local PG Proxy:** `tdb login`, `tdb connect`, `/connect-remote`, `/disconnect-remote`, and `tdb proxy <db> --listen 127.0.0.1:5433`.
- **Pure-Python PEP 249 SDK (`tdb-client 1.1.0`):** Zero runtime deps; supports both local `.db` files via C ABI v5 (`tdb_client.open_local(...)` / `connect("app.db")`) and remote HTTPS (`connect("https://...", db="app.db")`).
- **`pg_catalog` Emulation:** `PgCatalogEmulator.java` serving `pg_namespace`, `pg_class`, `pg_attribute`, `pg_type`, `information_schema.*`, and driver probes for DBeaver/DataGrip/`psql`.

### Phase 10 — Security Parity, Engine RBAC, FTS5-Lite, Durability Benchmarks, Fuzzing, Hot Backup & WASM
- **10.1 Native `tdb serve` Security Parity:** Added `AUTH` (`0x05`), `DB_USER_UPSERT` (`0x0A`), `DB_USER_SWITCH` (`0x0B`), `DB_USER_LIST` (`0x0C`), fail-closed `--require-auth` (auto-enabled on non-loopback binds unless `--allow-insecure-no-auth`), and optional OpenSSL TLS 1.3 (`-DTDB_ENABLE_TLS=ON`).
- **10.2 Engine-Enforced PAT RBAC & `allowedTables`:** Added additive `tdb_session_set_scoped_principal` C ABI helper, opcode `SESSION_SET_SCOPE` (`0x14` → `0x8E`) across Java FFM/server and `tdb-net`, recursive subquery/CTE/DML table checks in `src/common/auth.cpp`, and `Allowed Tables` input/display in `/settings/tokens`.
- **10.3 FTS5-Lite:** Porter-lite stemming, English stop words, `prefix*`, `"exact phrase"`, `-negation`/`NOT`, and per-query cached real corpus `total_docs`/`avg_doc_len`/`doc_frequency` BM25 scoring (removing hardcoded `total_docs = 4`).
- **10.4 Durability Benchmarks & Fuzz/Crash Suite:** Added `--fast`, `--durable`, `--all`, `--json` flags in `benchmarks/bench_main.cpp`, plus `tests/recovery/fuzz_crash_test.cpp` (500-op deterministic SQL model checker + 20 plain/encrypted torn-tail WAL crash recovery cases).
- **10.5 Online Hot Backup & Experimental WASM:** Added `Database::backup_to()`, `BACKUP TO '<path>';`, `tdb_backup_to()`, `tdb backup` CLI, `#if !defined(__EMSCRIPTEN__)` guards in `disk_manager.cpp`, `-DTDB_BUILD_WASM=ON` in `CMakeLists.txt`, and `docs/wasm.md`.

---

## 4. Measured Release Benchmarks (`./build/release/tdb_bench --all`)

Apple Silicon, Release `-O3`, 512-frame `BufferPool`, measured 2027-01-02:

### Fast Engine (`sync_on_commit = false`)

| Workload | Ops | Throughput | p50 (µs) | p99 (µs) |
| :--- | ---: | ---: | ---: | ---: |
| Sequential Inserts (10k rows, batched) | 10,000 | **300,235 ops/s** | 2.3 | 24.2 |
| Indexed Point Lookups (PK B+ Tree) | 5,000 | **312,697 ops/s** | 2.9 | 8.0 |
| Indexed Range Scans (25-row windows) | 1,000 | **70,615 ops/s** | 12.7 | 45.1 |
| Transactional Point Updates | 2,000 | **109,901 ops/s** | 8.1 | 32.5 |
| **Concurrent Reads (8 threads)** | 16,000 | **156,679 ops/s** | — | — |
| **50k Vec. Scan + Filter + `GROUP BY`** | 50,000 | **24.97 ms** | — | — |

### Durability & Encryption (`sync_on_commit = true` / AES-256-GCM)

| Workload | Ops | Throughput | p50 (µs) | p99 (µs) |
| :--- | ---: | ---: | ---: | ---: |
| Durable Single-Row Commits (`sync=true`) | 500 | **35,680 ops/s** | 24.5 | 88.7 |
| Durable Batched Inserts (10k, `sync=true`) | 10,000 | **298,842 ops/s** | 2.2 | 22.9 |
| Group Commit 8T (`linger=0us`, `sync=true`) | 1,600 | **65,421 ops/s** | 108.3 | 335.8 |
| Group Commit 8T (`linger=500us`, `sync=true`) | 1,600 | **7,789 ops/s** | 737.9 | 3,410.3 |
| AES-256-GCM Inserts (10k, `sync=false`) | 10,000 | **15,377 ops/s** | 2.2 | 426.3 |
| AES-256-GCM PK Lookups (5k, `sync=false`) | 5,000 | **329,176 ops/s** | 2.8 | 7.6 |
| AES-256-GCM Durable Commits (500, `sync=true`) | 500 | **4,536 ops/s** | 165.6 | 2,079.5 |

> *Notes:* macOS `::fsync()` without `F_FULLFSYNC` does not guarantee full drive cache flush on power cut, so raw Linux/NVMe `fdatasync` latency will differ. AES-256-GCM is pure zero-dependency C++23 software crypto (warm buffer-pool PK reads incur zero decryption overhead; cold page/WAL writes reflect software GCM cost).

---

## 5. Honest Remaining Gaps vs. Established Competitors

1. **Distributed Replication / HA:** Single-node engine only (`BACKUP TO` provides consistent point-in-time single-file snapshots, not streaming WAL replication or Raft failover like LibSQL/Turso).
2. **Multi-Process Concurrent Writes:** Concurrent multi-process *reads* work (`LOCK_SH`), but concurrent multi-process *writes* require `tdb serve` or `tdb-server`.
3. **Battle-Testing Depth:** Automated unit/integration/fuzz/crash tests cover core invariants well, but cannot yet match SQLite's or DuckDB's decades of continuous SQL fuzzing and power-loss hardware testing.
4. **WASM & Mobile Maturity:** `-DTDB_BUILD_WASM=ON` is experimental (MEMFS/IDBFS only, no native socket server); no official iOS/Android packaged SDKs yet.
5. **Hardware-Accelerated Encryption:** Pure software AES-256-GCM keeps default builds dependency-free at the cost of lower cold encrypted write throughput than AES-NI / ARMv8 Crypto Extension implementations.

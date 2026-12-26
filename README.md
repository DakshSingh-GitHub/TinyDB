# TinyDB

TinyDB is a portable, single-file, ACID-compliant relational database engine written from scratch in **C++23** with **zero external runtime dependencies**—combining PostgreSQL-grade transactions (MVCC + true SSI + 2PC), built-in PBKDF2 RBAC + AES-256-GCM encryption, vectorized analytics, BM25 full-text search, a native binary TCP server (`tinydb serve`), a Java 25 FFM multi-DB server with TLS 1.3 / JDBC / PostgreSQL wire compatibility (`tinydb-net`), and a Next.js 15 web studio (`tdb-net`).

See [docs/architecture.md](docs/architecture.md) for engine architecture, [USP.md](USP.md) for the competitive analysis, and [CONTEXT.md](CONTEXT.md) for the Phase 1–9 engineering changelog.

## Highlights

- **Sharded Storage Engine & Encryption at Rest**: 4 KB slotted heap pages with overflow chains (no 4 KB row cap), persistent free-page reclamation (`DB_FORMAT_VERSION = 2`), WAL-logged `VACUUM` + file-shrinking `VACUUM FULL`, disk-boundary Slice-by-8 CRC32 page checksums, **16-shard cache-line-aligned `BufferPool`** (`ARC` default + `Clock`, open-addressing `FlatPageTable`, 8-entry thread-local read cache, optional POSIX/Win32 `mmap`), cross-platform POSIX + Win32 `DiskManager` (including shared `read_only` opens), and optional zero-dep **AES-256-GCM** encryption at rest (`TDBE` `.db` / `TWE1` `.wal`).
- **PostgreSQL-Grade Transactions & ARIES Recovery**: Fine-grained `schema_latch_` + per-session `session_mutex_` concurrency, row-level MVCC (`xmin`/`xmax` chains), Cahill-style **Serializable Snapshot Isolation (SSI)** catching write skew, crash-surviving **Two-Phase Commit (2PC)** (`PREPARE TRANSACTION`, `COMMIT PREPARED`, `ROLLBACK PREPARED`), nested `SAVEPOINT`s, Intent Lock Manager with Wait-For Graph deadlock detection, physiological B+ Tree WAL (~75 B/op), dual 256 KiB group-commit WAL buffers (`fdatasync`), and 3-phase ARIES CLR recovery with WAL-free clean-close portability.
- **In-Place B+ Trees & BM25 Full-Text Search**: `PACKED_FIXED` (14 B leaf / 18 B internal) and zero-alloc `SLOTTED` pages with composite `(key, RID)` separators, shared index latches, descending range scans, `IndexOnlyScan`, and inverted `FULLTEXT` BM25 indexes (`MATCH(col, 'query')`).
- **Cost-Based Optimizer & Hybrid Execution**: `ANALYZE` + `__tinydb_stats` equi-depth histograms, System-R bitmask DP join ordering, index-order `LIMIT` pushdown, `work_mem` external merge sort, compiled plan cache + 64-entry LRU parse cache, zero-copy `next_into()` OLTP executors, **1,024-row vectorized `ColumnBatch`** scan/filter/`GROUP BY`, and pull-based streaming cursors.
- **Rich SQL Surface (11 Data Types)**: `INT64`, `DOUBLE`, `VARCHAR`, `BOOL`, `BLOB`, `TIMESTAMP`, `DATE`, `JSON`, exact 128-bit `NUMERIC(p, s)`, RFC 4122 `UUID` (`GEN_RANDOM_UUID()`), `NULL`, plus `SERIAL`/`AUTO_INCREMENT`, prepared statements (`?`/`$1`), `JOIN`s, `GROUP BY`/`HAVING`/`DISTINCT`, `WITH` CTEs, correlated/uncorrelated subqueries, `UNION`/`INTERSECT`/`EXCEPT`, persistent `VIEW`s, window functions (`OVER(...)`), row-level `TRIGGER`s, `ALTER TABLE`, composite PKs/indexes, `CHECK`, `FOREIGN KEY` (`ON DELETE CASCADE`), `ON CONFLICT`, and `RETURNING`.
- **Built-In RBAC & End-to-End Security**: Zero-dependency PBKDF2-HMAC-SHA256 authentication (`admin`/`editor`/`viewer` + table allowlists inside hidden `__tinydb_users`), device/parent `master.auth`, and **TLS 1.3** across the binary TCP wire protocol, JDBC driver, and Next.js studio.
- **Full-Stack Deployment**: Interactive raw-TTY CLI (`tinydb`), headless zero-JVM wire server (`tinydb serve`), Java 25 FFM virtual-thread multi-DB server (`tinydb-server` with `--pg-port` PG wire v3 and `jlink` slim JRE), full JDBC driver (`PreparedStatement`, batch, `getGeneratedKeys`, `DatabaseMetaData`, streamed `ResultSet`), and the **Tdb Net** browser studio (`https://tinydb-net.web.app`).

## Requirements

- **C++23 core**: CMake 3.24+, Clang 17+ / Apple Clang 16+ / GCC 13+ / MSVC (Win32), Ninja or Make (GoogleTest fetched automatically when `BUILD_TESTING=ON`).
- **TinyDB-Net (optional)**: Java 25+ JDK, Maven 3.9+.
- **Tdb Net web studio (optional)**: Node.js 22+.

## Build & Test

```sh
# Release build (recommended)
cmake --preset release
cmake --build build/release -j 8
ctest --test-dir build/release --output-on-failure

# Debug build
cmake --preset dev
cmake --build --preset dev
ctest --preset dev

# AddressSanitizer + UndefinedBehaviorSanitizer
cmake --preset sanitizers
cmake --build --preset sanitizers
ctest --preset sanitizers
```

Build and test the Java 25 server & JDBC modules:

```sh
mvn -B -f tinydb-net/pom.xml clean test
```

Type-check the Next.js 15 studio:

```sh
./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit
```

## CLI & Native Server Usage

```sh
# Launch interactive REPL (default database: tinydb.db)
./build/release/tinydb --db demo.db

# One-shot SQL execution
./build/release/tinydb --db demo.db --exec "CREATE TABLE users (id SERIAL PRIMARY KEY, name VARCHAR(64) NOT NULL, balance NUMERIC(12,2));"
./build/release/tinydb --db demo.db --exec "INSERT INTO users (name, balance) VALUES ('Alice', 120.50), ('Bob', 75.00) RETURNING id;"
./build/release/tinydb --db demo.db --exec "SELECT id, name, balance FROM users ORDER BY id ASC;"

# Run headless zero-JVM native TCP wire server
./build/release/tinydb serve demo.db --host 127.0.0.1 --port 9090

# Optional encrypted DB via env var
TINYDB_KEY="your-secret" ./build/release/tinydb serve vault.db --port 9090 --encryption-key-env TINYDB_KEY

# Run sample SQL script
./build/release/tinydb --db sample.db < examples/sample.sql
```

### Key Interactive REPL Commands

| Command | Description |
| :--- | :--- |
| `.tables` | List all tables in the database |
| `.schema [table]` | Display `CREATE TABLE`, `VIEW`, and `INDEX` DDL |
| `.indexes [table]` | List B+ Tree and `FULLTEXT` indexes |
| `.checkpoint` | Flush dirty pages to disk and checkpoint the WAL |
| `.stats` | Display page count, WAL size, buffer pool hit ratio, evictions, and disk I/O |
| `/explain <sql>` | Show cost-based query plan (`[rows=..., cost=...]`, scans, joins) |
| `/wal` | Inspect WAL status and recovery state |
| `/create-user` / `/switch-user` / `/alter-user` | Manage embedded RBAC users (`__tinydb_users`) |
| `.help` | Show full REPL command reference |
| `.exit` / `.quit` | Cleanly checkpoint, remove empty WAL, and exit |

## Supported SQL Overview

### Data Types (11)
- `INT` / `INTEGER` / `BIGINT` / `INT64` (checked 64-bit signed integer) & `SERIAL` / `AUTO_INCREMENT`
- `DOUBLE` / `FLOAT` / `REAL` (64-bit IEEE-754)
- `NUMERIC(p, s)` / `DECIMAL(p, s)` (exact 128-bit scaled decimal, up to 38 digits)
- `VARCHAR` / `VARCHAR(N)` / `TEXT` / `STRING` (UTF-8)
- `BOOL` / `BOOLEAN`, `BLOB` (`X'...'` hex literals), `DATE`, `TIMESTAMP`, `JSON` (RFC 8259 validated), `UUID` (`GEN_RANDOM_UUID()`), `NULL`

### DDL, DML & Transactions
```sql
CREATE TABLE users (
    id SERIAL PRIMARY KEY,
    email VARCHAR(128) NOT NULL UNIQUE,
    balance NUMERIC(12, 2) DEFAULT 0.00 CHECK (balance >= 0)
);
CREATE FULLTEXT INDEX idx_docs_fts ON docs (body);
CREATE OR REPLACE VIEW v_active_users AS SELECT id, email FROM users WHERE balance > 0;
CREATE TRIGGER trg_audit AFTER INSERT ON users FOR EACH ROW BEGIN
    INSERT INTO audit_log (msg) VALUES ('user_created');
END;

-- Analytical query with window function, CTE, JOIN, and BM25 FTS
WITH top_orders AS (
    SELECT u.email, o.total_usd,
           RANK() OVER (ORDER BY o.total_usd DESC) AS rnk
    FROM orders o
    INNER JOIN users u ON u.id = o.user_id
)
SELECT * FROM top_orders WHERE rnk <= 10;

SELECT id, MATCH(body, 'acid mvcc') AS score FROM docs WHERE MATCH(body, 'acid mvcc') > 0 ORDER BY score DESC;

-- Transactions, isolation, savepoints & 2PC
BEGIN ISOLATION LEVEL SERIALIZABLE;
SAVEPOINT sp1;
INSERT INTO users (email, balance) VALUES ('a@b.com', 50.00) ON CONFLICT DO NOTHING RETURNING id;
COMMIT;
-- Also: PREPARE TRANSACTION 'gid'; / COMMIT PREPARED 'gid'; / ROLLBACK PREPARED 'gid';
-- Maintenance: ANALYZE [table]; / VACUUM [FULL];
```

## Embedded C++23 API

See [examples/quickstart.cpp](examples/quickstart.cpp) (`./build/release/tinydb_quickstart`):

```cpp
#include "tinydb/database.hpp"

auto db = tinydb::Database::open("app.db");
(*db)->execute("CREATE TABLE items (id SERIAL PRIMARY KEY, name VARCHAR(64), price NUMERIC(10, 2));");
(*db)->execute("INSERT INTO items (name, price) VALUES ('Widget', 19.95);");
auto res = (*db)->execute("SELECT id, name, price FROM items WHERE id = 1;");
```

## Benchmarks

Run `./build/release/tinydb_bench` (Apple Silicon, Release `-O3`, 512-frame `BufferPool`, `sync_on_commit = false`):

| Workload | Ops | Throughput | p50 Latency | p99 Latency |
| :--- | ---: | ---: | ---: | ---: |
| Sequential Inserts (10k rows, batched) | 10,000 | **340,184 ops/s** | 2.0 µs | 20.2 µs |
| Indexed Point Lookups (PK B+ Tree) | 5,000 | **359,077 ops/s** | 2.6 µs | 4.2 µs |
| Indexed Range Scans (25-row windows) | 1,000 | **80,559 ops/s** | 11.8 µs | 19.7 µs |
| Transactional Point Updates | 2,000 | **127,073 ops/s** | 7.4 µs | 25.6 µs |
| Prepared Inserts (10k rows, batched) | 10,000 | **225,943 ops/s** | 3.5 µs | 21.2 µs |
| Prepared Point Lookups (PK B+ Tree) | 5,000 | **232,398 ops/s** | 4.1 µs | 5.8 µs |
| Prepared Range Scans (25-row windows) | 1,000 | **72,606 ops/s** | 13.4 µs | 21.2 µs |
| Prepared Point Updates | 2,000 | **81,020 ops/s** | 11.8 µs | 34.7 µs |

- **Concurrent Reads (8 threads, 16,000 ops):** `154,805 ops/s` (`103.4 ms`)
- **50k Analytical Scan + Filter + `GROUP BY` (Vectorized 1,024-row `ColumnBatch`):** `25.18 ms`

Verification: **99/99 C++ tests**, **33/33 Java Maven tests**, **0 Next.js TypeScript errors**.

## TinyDB-Net (Java 25 Server, TLS 1.3, PG Wire & JDBC)

`tinydb-net` provides a multi-database virtual-thread server powered by Java 25 Foreign Function & Memory (FFM, `TINYDB_ABI_VERSION = 5`) with zero JNI boilerplate:

```bash
# Run multi-DB server with TLS 1.3 and optional PostgreSQL wire v3 listener
java --enable-native-access=ALL-UNNAMED \
  -jar tinydb-net/tinydb-server/target/tinydb-server-0.1.0-SNAPSHOT.jar \
  --db ./app.db --host 127.0.0.1 --port 9090 --pg-port 5433 \
  --tls-cert cert.pem --tls-key key.pem --require-tls
```

JDBC connection (`PreparedStatement`, batching, `getGeneratedKeys()`, `DatabaseMetaData`, streamed `ResultSet`, TLS 1.3):

```java
String url = "jdbc:tinydb://127.0.0.1:9090/app.db?user=tdb&password=secret&ssl=true&fetchSize=500";
try (Connection conn = DriverManager.getConnection(url);
     PreparedStatement ps = conn.prepareStatement("SELECT id, name FROM items WHERE id = ?")) {
    ps.setLong(1, 1L);
    try (ResultSet rs = ps.executeQuery()) {
        while (rs.next()) { /* ... */ }
    }
}
```

## Project Layout

```text
include/tinydb/
  database.hpp, c_api.h, version.hpp
  common/       types.hpp, status.hpp, config.hpp, serializer.hpp, crypto.hpp, auth.hpp
  storage/      disk_manager.hpp, slotted_page.hpp, arc_replacer.hpp, buffer_pool.hpp
  transaction/  wal_manager.hpp, transaction_manager.hpp, lock_manager.hpp, mvcc.hpp
  index/        bplus_tree.hpp, fts_index.hpp
  query/        catalog.hpp, lexer.hpp, ast.hpp, parser.hpp, statistics.hpp,
                optimizer.hpp, executor.hpp, vectorized.hpp
  server/       wire_server.hpp
src/            Corresponding C++23 implementations
tinydb-net/     Java 25 FFM bridge, binary protocol, multi-DB TLS 1.3 server, PG wire, JDBC
tdb-net/        Next.js 15 / React 19 SQL studio, CLI-parity terminal, Cloud Storage sync
tests/          unit/, integration/, recovery/ GoogleTest suites (99 tests)
benchmarks/     bench_main.cpp (OLTP, concurrent, prepared, and vectorized benchmarks)
examples/       quickstart.cpp, sample.sql
Dockerfile      Combined C++23 + jlink Java 25 JRE + Next.js 15 studio image
Dockerfile.server  Headless server-only image
```

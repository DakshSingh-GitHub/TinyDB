# TinyDB Enhancement Plan — Closing Core Gaps & Cementing the USP

This plan addresses all four gap areas identified in [USP.md](./USP.md), ordered by **architectural dependency** so foundational fixes (concurrency, storage format, WAL) land before higher-level features (SQL operators, optimizer, JDBC, security).

---

## Status Overview

| Phase | Focus Area | Primary Outcome | Status |
| :--- | :--- | :--- | :--- |
| **Phase 1** | Concurrency & Multi-Tenancy | Parallel reads/writes in C++, multi-DB `TinyDBServer`, cross-platform `DiskManager` | **Completed** |
| **Phase 2** | Storage Limits & Throughput | >4 KB rows (overflow pages), space reclamation, WAL-safe `VACUUM`, physiological B+Tree WAL & group commit | **Completed** |
| **Phase 3** | SQL & Data Types | `JOIN`, `GROUP BY`/aggregates, `ALTER TABLE`, `FK`, `BLOB`/`TIMESTAMP`/`JSON`, parameterized SQL | **Completed** |
| **Phase 4** | Optimizer & Streaming | `ANALYZE` stats, cost-based plans, index-order `ORDER BY`, external sort, >16 MiB streaming | **Completed** |
| **Phase 5** | JDBC & Ecosystem | `PreparedStatement`, `DatabaseMetaData`, JDBC auth, optional PostgreSQL wire v3 | **Completed** |
| **Phase 6** | Security & Footprint | TLS 1.3 on TCP, AES-256-GCM encryption at rest, `jlink` slim image / native `tinydb serve` | **Completed** |

```mermaid
flowchart LR
    P1["Phase 1: Concurrency & Multi-Tenancy ✅"] --> P2["Phase 2: Storage, Overflow & WAL Speed ✅"]
    P2 --> P3["Phase 3: SQL, Types & Prepared Stmts ✅"]
    P3 --> P4["Phase 4: Cost Optimizer & Streaming ✅"]
    P3 --> P5["Phase 5: Full JDBC & Ecosystem ✅"]
    P1 --> P6["Phase 6: TLS, Encryption & Footprint ✅"]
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

## Phase 4: Cost-Based Optimizer, External Merge Sort & Streaming Results (Completed)

> **Goal:** Replace heuristic scan/join selection with statistics-driven cost optimization (`ANALYZE` + histograms + DP join ordering + index-order `ORDER BY ... LIMIT`), spill large sorts past `work_mem`, and lift the 16 MiB single-frame result ceiling with pull-based streaming cursors.

---

### Sub-Task 4.1a: `ANALYZE` Statement, `__tinydb_stats` System Table & Equi-Depth Histograms — Done

#### 1. Target Files & Exact Signatures
- **Modify:**
  - `include/tinydb/query/lexer.hpp`, `src/query/lexer.cpp` — add `TokenType::KW_ANALYZE` (`"ANALYZE"`).
  - `include/tinydb/query/ast.hpp` — add `struct AnalyzeStmt { std::optional<std::string> table_name; };` and append `AnalyzeStmt` to `Statement` variant.
  - `include/tinydb/query/parser.hpp`, `src/query/parser.cpp` — parse `ANALYZE [table_name];` in `parse_statement()`.
  - `src/common/auth.cpp` — in `authorize_statement()`, require `principal.is_privileged()` for `AnalyzeStmt` and reject internal table names (`__tinydb_*`) for non-`System` roles.
  - `src/database.cpp` — treat `AnalyzeStmt` as exclusive-latch (`is_ddl_or_vacuum = true`) in `execute_statement_on_session()`.
  - `include/tinydb/common/auth.hpp` — add `inline constexpr std::string_view kStatsTableName = "__tinydb_stats";`.
  - `include/tinydb/query/executor.hpp`, `src/query/executor.cpp` — add `Result<QueryResult> exec_analyze(const AnalyzeStmt& stmt, transaction::Transaction* txn);` and dispatch `AnalyzeStmt` in `QueryEngine::execute_statement()`.
- **Create:**
  - `include/tinydb/query/statistics.hpp`, `src/query/statistics.cpp` (register `src/query/statistics.cpp` in `CMakeLists.txt` `tinydb_core`).

```cpp
// include/tinydb/query/statistics.hpp
namespace tinydb::query {

inline constexpr std::size_t MAX_HISTOGRAM_BUCKETS = 64;

struct ColumnStats {
    std::string column_name;
    uint64_t null_count{0};
    uint64_t ndv{0};              // distinct non-null values
    std::optional<Value> min_val;
    std::optional<Value> max_val;
    // Equi-depth bucket upper bounds (sorted ascending; size <= MAX_HISTOGRAM_BUCKETS).
    // Empty for BLOB/JSON/BOOL or when ndv == 0.
    std::vector<Value> histogram_bounds;
};

struct TableStats {
    std::string table_name;       // lowercase
    uint64_t row_count{0};
    uint64_t page_count{0};
    int64_t analyzed_at_micros{0};
    std::unordered_map<std::string, ColumnStats> columns; // key: lowercase column_name
};

class StatsCatalog {
public:
    [[nodiscard]] std::optional<TableStats> get_table_stats(std::string_view table_name) const;
    void put_table_stats(TableStats stats);
    void erase_table_stats(std::string_view table_name);
    void clear();

    [[nodiscard]] static std::string encode_histogram_json(const std::vector<Value>& bounds);
    [[nodiscard]] static std::vector<Value> decode_histogram_json(std::string_view json,
                                                                  DataType col_type);
private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, TableStats> tables_;
};

} // namespace tinydb::query
```

#### 2. Data Contracts & Internal System Table Schema
- **System table `__tinydb_stats`** (auto-created on first `ANALYZE` if missing; excluded from `tinydb_schema_json` because `auth::is_internal_table("__tinydb_stats") == true`):
  | Column | Type | Constraints | Description |
  | :--- | :--- | :--- | :--- |
  | `table_name` | `VARCHAR` | `NOT NULL` | Lowercase user table name |
  | `column_name` | `VARCHAR` | `NOT NULL` | Lowercase column name (`"*"` for table-level row if 0 cols) |
  | `row_count` | `INT64` | `NOT NULL` | Total live visible tuples at `ANALYZE` time |
  | `page_count` | `INT64` | `NOT NULL` | Distinct heap pages in table chain |
  | `null_count` | `INT64` | `NOT NULL` | Count of `NULL` values in column |
  | `ndv` | `INT64` | `NOT NULL` | Number of distinct non-null values |
  | `min_val` | `VARCHAR` | `NULL` | `value_to_string(min)` |
  | `max_val` | `VARCHAR` | `NULL` | `value_to_string(max)` |
  | `histogram_json` | `JSON` | `NULL` | JSON array of serialized bound strings, e.g. `["10","25","50"]` |
  | `analyzed_at` | `TIMESTAMP` | `NOT NULL` | UTC microseconds when analyzed |
  - **Primary Key:** composite `PRIMARY KEY (table_name, column_name)`.

#### 3. Algorithms & Invariants
- `exec_analyze()`:
  1. Resolve target tables: if `stmt.table_name` is set, verify table exists (error `SemanticError` if missing); otherwise collect all non-internal tables from `catalog_->list_tables()`.
  2. For each table, walk heap pages counting distinct `page_count` and scanning all MVCC-visible live tuples (`SeqScanExecutor`).
  3. For each column `c`: count `null_count`, collect non-null values into a vector (reservoir-sampled to at most `16,384` values if `row_count > 16,384`, scaling `ndv` via `min(row_count - null_count, sample_ndv * row_count / sample_size)`).
  4. Sort non-null sample with `compare_keys()`. Set `min_val = sample.front()`, `max_val = sample.back()`.
  5. For orderable types (`INT64`, `DOUBLE`, `VARCHAR`, `TIMESTAMP`, `DATE`), compute `B = min(MAX_HISTOGRAM_BUCKETS, ndv)` equi-depth bounds at indices `floor((i * (N - 1)) / B)` for `i = 1..B`.
  6. Upsert rows into `__tinydb_stats` inside `txn` (delete previous rows for `table_name`, insert new rows) and update the in-memory `StatsCatalog`.
- On `Database::open()`, load `__tinydb_stats` (if it exists) into `StatsCatalog` (read-only safe). On `DROP TABLE`, call `stats_catalog->erase_table_stats(table_name)`.

#### 4. Edge Cases & Verification Criteria
- **Edge cases:** Empty table (`row_count = 0`, `ndv = 0`, `min_val = NULL`, `max_val = NULL`, `histogram_bounds = {}`); all-`NULL` column; `BLOB`/`JSON`/`BOOL` columns skip histogram generation (`histogram_json = "[]"`); `ANALYZE` inside an aborted transaction must reload `StatsCatalog` from disk on `ROLLBACK`.
- **Verification:**
  - Add unit/integration test `Phase4AnalyzeStatsAndHistograms` in `tests/integration/sql_integration_test.cpp` verifying `ANALYZE`, persistence across reopen, and non-admin rejection.
  - Run: `cmake --build cmake-build-debug -j 8 && ctest --test-dir cmake-build-debug -R Phase4Analyze --output-on-failure`

---

### Sub-Task 4.1b: Cost Model, Selectivity Estimator & Scan/Join Operator Selection — Done

#### 1. Target Files & Exact Signatures
- **Create:**
  - `include/tinydb/query/optimizer.hpp`, `src/query/optimizer.cpp` (add to `CMakeLists.txt` `tinydb_core`).
- **Modify:**
  - `include/tinydb/query/executor.hpp`, `src/query/executor.cpp` — add `IndexOnlyScanExecutor`, wire `Optimizer` into `QueryEngine::build_scan_executor()`, `exec_select_with_ctes()`, and `explain_statement()`.

```cpp
// include/tinydb/query/optimizer.hpp
namespace tinydb::query {

struct CostConstants {
    static constexpr double SEQ_PAGE_COST        = 1.0;
    static constexpr double RANDOM_PAGE_COST     = 4.0;
    static constexpr double CPU_TUPLE_COST       = 0.01;
    static constexpr double CPU_INDEX_TUPLE_COST = 0.005;
    static constexpr double CPU_OPERATOR_COST    = 0.0025;
    static constexpr double HASH_BUILD_COST      = 0.015;
    static constexpr double HASH_PROBE_COST      = 0.005;
    static constexpr double DEFAULT_ROW_COUNT    = 1000.0;
    static constexpr double DEFAULT_PAGE_COUNT   = 10.0;
    static constexpr double DEFAULT_NDV          = 100.0;
};

struct CostEstimate {
    double startup_cost{0.0};
    double total_cost{0.0};
    double estimated_rows{1.0};
};

enum class ScanStrategy : uint8_t {
    SEQ_SCAN = 0,
    INDEX_SCAN = 1,
    INDEX_ONLY_SCAN = 2,
};

struct ScanPlanChoice {
    ScanStrategy strategy{ScanStrategy::SEQ_SCAN};
    std::optional<IndexInfo> index;
    std::optional<Value> low;
    std::optional<Value> high;
    bool low_inclusive{true};
    bool high_inclusive{true};
    bool descending{false};
    CostEstimate cost;
};

enum class JoinStrategy : uint8_t {
    HASH_JOIN = 0,
    NESTED_LOOP_JOIN = 1,
};

struct JoinPlanChoice {
    JoinStrategy strategy{JoinStrategy::NESTED_LOOP_JOIN};
    bool swap_build_probe{false}; // true => build hash table on left instead of right (INNER only)
    const Expr* left_key{nullptr};
    const Expr* right_key{nullptr};
    CostEstimate cost;
};

class Optimizer {
public:
    explicit Optimizer(const StatsCatalog* stats) noexcept : stats_(stats) {}

    [[nodiscard]] double estimate_selectivity(const TableInfo& table, const Expr* predicate,
                                              const std::vector<Value>* params = nullptr) const;
    [[nodiscard]] ScanPlanChoice choose_scan(const TableInfo& table, const Expr* where_clause,
                                             const std::vector<SelectItem>* select_list,
                                             const std::vector<OrderByItem>* order_by,
                                             std::optional<uint64_t> limit,
                                             bool has_group_by,
                                             const std::vector<Value>* params = nullptr) const;
    [[nodiscard]] JoinPlanChoice choose_join(JoinType join_type,
                                             const TableInfo& left_schema, double left_rows,
                                             const TableInfo& right_schema, double right_rows,
                                             const Expr* on_condition) const;
private:
    const StatsCatalog* stats_{nullptr};
};

} // namespace tinydb::query
```

#### 2. Algorithms, Cost Formulas & Invariants
- **Selectivity Estimation `S(pred)`** (clamped to `[1e-6, 1.0]`):
  - `NULL` / empty predicate: `1.0`.
  - `col = const`: if `ndv > 0`, `1.0 / ndv` (if `const < min_val || const > max_val`, `1e-4`); else `0.01`.
  - `col != const`: `1.0 - S(col = const)`.
  - `col < const` / `<=` / `>` / `>=`: if `histogram_bounds` has `B >= 2` entries, binary-search `const` in `histogram_bounds` to find bucket index `k` and return `(k + 0.5) / B` (for `<`/`<=`) or `1.0 - (k + 0.5) / B` (for `>`/`>=`); fallback `0.33`.
  - `BETWEEN low AND high`: `max(1e-4, S(col <= high) - S(col < low))` (fallback `0.25`).
  - `IN (e1, ..., ek)`: `min(1.0, k * S(col = e1))`.
  - `LIKE` / `ILIKE`: `0.10` if pattern has non-wildcard prefix, else `0.25`.
  - `IS NULL`: `null_count / max(1, row_count)` (fallback `0.05`); `IS NOT NULL`: `1.0 - S(IS NULL)`.
  - `A AND B`: `S(A) * S(B)`; `A OR B`: `S(A) + S(B) - S(A) * S(B)`; `NOT A`: `1.0 - S(A)`.
- **Scan Cost Formulas** (let `N = row_count`, `P = page_count`, `s = selectivity`, `R = max(1.0, N * s)`):
  - `SeqScan`: `total = P * SEQ_PAGE_COST + N * (CPU_TUPLE_COST + CPU_OPERATOR_COST)`.
  - `IndexScan` (over matching index with range selectivity `s_idx`, `R_idx = max(1.0, N * s_idx)`):
    - Tree height `h = max(1.0, ceil(log2(max(2.0, N)) / 6.0))` (order ~64).
    - Leaf pages `P_leaf = max(1.0, R_idx / 64.0)`.
    - Heap fetches `H_pages = min(P, R_idx)` (random I/O).
    - `total = (h + P_leaf) * SEQ_PAGE_COST + H_pages * RANDOM_PAGE_COST + R_idx * (CPU_INDEX_TUPLE_COST + CPU_TUPLE_COST)`.
  - `IndexOnlyScan` (eligible iff single-column non-composite index AND every column referenced in `SELECT`, `WHERE`, `ORDER BY` is the indexed column AND no `SELECT *`):
    - Still verifies MVCC header visibility at `RID` without deserializing full tuple payload:
    - `total = (h + P_leaf) * SEQ_PAGE_COST + R_idx * (CPU_INDEX_TUPLE_COST + 0.25 * RANDOM_PAGE_COST)`.
  - Choose minimum `total_cost`; ties broken in order `INDEX_ONLY_SCAN > INDEX_SCAN > SEQ_SCAN`.
- **Join Cost Formulas**:
  - `NestedLoopJoin`: `total = left_rows * right_rows * CPU_OPERATOR_COST`.
  - `HashJoin` (eligible for equi-join `left_expr = right_expr` on `INNER`/`LEFT`/`RIGHT`):
    - `build_rows = (join_type == INNER) ? min(left_rows, right_rows) : right_rows`.
    - `probe_rows = (join_type == INNER) ? max(left_rows, right_rows) : left_rows`.
    - `total = build_rows * HASH_BUILD_COST + probe_rows * HASH_PROBE_COST`.
  - Choose `HashJoin` when eligible and `hash_cost <= nl_cost`.

#### 3. Edge Cases & Verification Criteria
- **Edge cases:** Unanalyzed tables fall back cleanly to `DEFAULT_ROW_COUNT / DEFAULT_PAGE_COUNT / DEFAULT_NDV`; selective point lookup (`id = 5` on 10k rows) chooses `IndexScan`/`IndexOnlyScan`; unselective range (`id > 0` covering 99% of rows) chooses `SeqScan` over `IndexScan`!
- **Verification:**
  - Add unit tests in `tests/unit/optimizer_test.cpp` (register in `tests/CMakeLists.txt`) testing selectivity, `SeqScan` vs `IndexScan` vs `IndexOnlyScan` crossover, and `HashJoin` vs `NestedLoopJoin`.
  - Run: `cmake --build cmake-build-debug -j 8 && ctest --test-dir cmake-build-debug -R Optimizer --output-on-failure`

---

### Sub-Task 4.1c: Index-Order `ORDER BY ... LIMIT` Pushdown & DP Join Ordering — Done

#### 1. Target Files & Exact Signatures
- **Modify:**
  - `include/tinydb/index/bplus_tree.hpp`, `src/index/bplus_tree.cpp`:
    - Add `bool descending = false` parameter to `BPlusTree::range_scan(...)` and `RangeIterator`.
    - Add `Result<PageID> find_rightmost_leaf() const;` and `Result<std::pair<ReadPageGuard, Node>> find_rightmost_leaf_crabbed() const;`.
    - When `descending == true`, `RangeIterator` starts at `high` (or rightmost leaf if `!high`), iterates entries in reverse, and follows `prev_page_id` until `low` is crossed or `INVALID_PAGE_ID`.
  - `include/tinydb/query/executor.hpp`, `src/query/executor.cpp`:
    - Add `bool descending = false` to `IndexScanExecutor` and `IndexOnlyScanExecutor`.
    - Skip wrapping `SortExecutor` when `ScanPlanChoice::strategy != SEQ_SCAN` and `order_by_satisfied_by_index == true`.
  - `include/tinydb/query/optimizer.hpp`, `src/query/optimizer.cpp`:
    - Add `std::vector<std::size_t> order_inner_joins_dp(const std::vector<JoinNode>& nodes, const std::vector<JoinEdge>& edges) const;`.

#### 2. Algorithms & Invariants
- **`ORDER BY ... LIMIT` Index Pushdown Eligibility:**
  1. Single-table query (no `JOIN`s, no `GROUP BY`, no `DISTINCT`).
  2. `order_by.size() == 1`, ordering by a simple `ColumnRefExpr` `col`.
  3. Table has a non-composite index `idx` on `col`.
  4. Either `WHERE` is empty or `WHERE` uses the same index `idx`.
  5. Cost of ordered `IndexScan(LIMIT k)` = `(h + ceil(k / 64.0)) * SEQ_PAGE_COST + min(P, k) * RANDOM_PAGE_COST + k * CPU_TUPLE_COST`, compared against `SeqScan + Sort` (`N * log2(N) * CPU_OPERATOR_COST`). When cheaper, set `descending = !order_by[0].ascending` and omit `SortExecutor`.
- **DP Join Ordering (System-R bottom-up over contiguous `INNER JOIN` blocks):**
  1. Partition the `FROM` + `JOIN` list at `LEFT`/`RIGHT` outer join boundaries (outer joins act as ordering barriers so semantics are never altered).
  2. For each contiguous `INNER`/`CROSS` block of `N` tables:
     - If `2 <= N <= 8`: run exact DP over bitmasks `mask ∈ [1, (1 << N) - 1]`.
       - Base case: `dp[1 << i] = {cost: table_scan_cost[i], rows: est_rows[i], order: {i}}`.
       - Transition: for each `mask` of popcount `k >= 2`, try splitting `mask = left_mask | right_mask` (left-deep: `right_mask = 1 << j` for each bit `j ∈ mask`), compute join cost + output cardinality `left_rows * right_rows * join_selectivity` (using `1 / max(ndv_l, ndv_r)` for equi-join edges, `1.0` for cross joins).
       - Deterministic tie-breaker: prefer smaller `total_cost`, then smaller `left_mask`, then smaller `j`.
     - If `N > 8`: greedy left-deep heuristic (pick lowest-cost next table with an equi-join edge first, else lowest cardinality).
- **`EXPLAIN` Output Format:**
  - Append `[rows=<est_rows>, cost=<startup>..<total>]` to each plan node and show `IndexScan(t via idx, DESC)` / `IndexOnlyScan(...)` / `HashJoin(...)` / `NestedLoopJoin(...)`.

#### 3. Edge Cases & Verification Criteria
- **Edge cases:** `ORDER BY id DESC LIMIT 5` on empty table; `ORDER BY id DESC` with `NULL` values (note: B+Tree excludes `NULL` keys on nullable columns — ONLY push down `ORDER BY` on `NOT NULL` columns or when `WHERE col IS NOT NULL` is present so `NULL` rows are never silently dropped!); `LEFT JOIN` order must never be reordered across its barrier.
- **Verification:**
  - Add tests `Phase4IndexOrderLimitPushdown` and `Phase4DpJoinOrderingAndExplain` in `tests/integration/sql_integration_test.cpp`.
  - Run: `cmake --build cmake-build-debug -j 8 && ctest --test-dir cmake-build-debug -R "Phase4|BPlusTree" --output-on-failure`

---

### Sub-Task 4.2a: External Merge Sort (`work_mem` Spill-to-Disk) — Done

#### 1. Target Files & Exact Signatures
- **Modify:**
  - `include/tinydb/common/config.hpp` — add `std::size_t work_mem_bytes{4 * 1024 * 1024};` (4 MiB default) and `std::filesystem::path temp_dir{};` (defaults to `db_path.parent_path()`) to `Config`.
  - `include/tinydb/query/executor.hpp`, `src/query/executor.cpp` — pass `work_mem_bytes` and `temp_dir` via `ExecutionContext` into `SortExecutor`; add RAII `TempRunFile` and $k$-way min-heap merge inside `SortExecutor`.

#### 2. On-Disk Spill Run File Layout
- **File naming:** `<temp_dir>/<db_filename>.sort.<pid>.<counter>.run.tmp` (created with `O_CREAT | O_EXCL | O_RDWR` / `0600`).
- **Record format (sequential stream of sorted entries):**
  ```
  [u32_le key_tuple_byte_len][serialized key Tuple][u32_le row_tuple_byte_len][serialized row Tuple]
  ```
  Uses existing `serialize_tuple()` / `deserialize_tuple()` so all 9 `DataType`s (including `BLOB`, `TIMESTAMP`, `DATE`, `JSON`, `NULL`) round-trip losslessly.

#### 3. Algorithm & Lifecycle Invariants
- In `SortExecutor::init()`:
  1. Read rows from `child_->next()`, evaluate sort keys `keys`, and accumulate estimated byte size `acc_bytes += serialized_tuple_size(row) + serialized_tuple_size(keys) + 64`.
  2. If `acc_bytes <= work_mem_bytes`: sort in memory as today (zero disk I/O).
  3. Once `acc_bytes > work_mem_bytes`: `std::stable_sort` current in-memory run, write to a `TempRunFile`, clear memory buffer, reset `acc_bytes = 0`, and continue.
  4. At EOF of `child_`: if any runs were spilled, flush remaining in-memory rows as a final run, open read streams for all $k$ runs, and seed a `std::priority_queue` min-heap with 1 entry per run (preserving stability via `(keys, run_idx, seq_in_run)`).
- In `SortExecutor::next()`: pop top of min-heap, advance that run's file stream by 1 record, return popped `Tuple`.
- **Cleanup invariant:** `~SortExecutor()` and `SortExecutor::init()` unconditionally close and `std::filesystem::remove()` all temp run files even if an exception or `Error` aborts mid-sort.

#### 4. Edge Cases & Verification Criteria
- **Edge cases:** `work_mem_bytes` tiny (e.g. `4096` bytes in test) forcing 10+ spilled runs; empty input; single row larger than `work_mem_bytes` (flush as 1-row run); `NULL` sort keys (`NULL` sorts first via `compare_keys`); `LIMIT` terminating early still deletes all temp run files in `~SortExecutor()`.
- **Verification:**
  - Add test `Phase4ExternalMergeSortSpillsAndCleansUpTempFiles` in `tests/integration/sql_integration_test.cpp` using `Config{.work_mem_bytes = 8192}` on 2,000 rows and asserting exact sorted output + zero leftover `*.run.tmp` files.
  - Run: `cmake --build cmake-build-debug -j 8 && ctest --test-dir cmake-build-debug -R Phase4ExternalMergeSort --output-on-failure`

---

### Sub-Task 4.2b: Pull-Based Streaming Cursors (C++, C ABI v4, Java FFM, Wire & TS) — Done

#### 1. Target Files & Exact Signatures
- **C++ Core (`include/tinydb/database.hpp`, `src/database.cpp`, `include/tinydb/query/executor.hpp`, `src/query/executor.cpp`):**
  ```cpp
  struct CursorBatch {
      std::vector<std::string> columns; // populated on open
      std::vector<Tuple> rows;
      bool has_more{false};
      bool used_index{false};
      double elapsed_ms{0.0};
  };

  struct OpenCursorInfo {
      uint64_t cursor_id{0};
      CursorBatch initial_batch;
  };

  // On Session:
  static constexpr std::size_t MAX_OPEN_CURSORS = 32;
  [[nodiscard]] Result<OpenCursorInfo> open_cursor(std::string_view sql, uint32_t batch_size = 1000);
  [[nodiscard]] Result<OpenCursorInfo> open_cursor_prepared(uint64_t stmt_id,
                                                            std::span<const Value> params,
                                                            uint32_t batch_size = 1000);
  [[nodiscard]] Result<CursorBatch> fetch_cursor(uint64_t cursor_id, uint32_t batch_size = 1000);
  [[nodiscard]] Result<void> close_cursor(uint64_t cursor_id);
  ```
  - `QueryEngine::build_select_executor(...)` returns `{std::unique_ptr<Executor> plan, bool used_index}` without materializing all rows.
- **C ABI (`include/tinydb/c_api.h`, `src/c_api.cpp`):**
  - Bump `#define TINYDB_ABI_VERSION 4u`.
  - Add `typedef struct tinydb_cursor tinydb_cursor_t;` (opaque handle owning `std::shared_ptr<Database>`, `Session*`, and `uint64_t cursor_id`).
  ```c
  TINYDB_API int32_t tinydb_cursor_open(tinydb_session_t* session,
                                        const char* sql,
                                        tinydb_cursor_t** out_cursor,
                                        char** out_err);

  TINYDB_API int32_t tinydb_cursor_open_prepared(tinydb_session_t* session,
                                                 uint64_t stmt_id,
                                                 const tinydb_cell_t* params,
                                                 size_t num_params,
                                                 tinydb_cursor_t** out_cursor,
                                                 char** out_err);

  /* Fetches up to max_rows rows into a newly allocated tinydb_result_t (caller frees with
   * tinydb_free_result). Sets *out_has_more = 1 if more rows remain, 0 at EOF. */
  TINYDB_API tinydb_result_t* tinydb_cursor_fetch(tinydb_cursor_t* cursor,
                                                  uint32_t max_rows,
                                                  uint8_t* out_has_more);

  TINYDB_API void tinydb_cursor_close(tinydb_cursor_t* cursor);
  ```
  - **Ownership / Lifetime:** Caller owns `tinydb_cursor_t*` and must call `tinydb_cursor_close()` before `tinydb_session_close()`. Closing a session automatically invalidates and destroys all open cursors on that session.
- **Java 25 & TypeScript:**
  - `tinydb-net/tinydb-native`: bump `EXPECTED_ABI_VERSION = 4` in `NativeBindings.java`, bind the 4 cursor symbols, add `TinyDBCursor implements AutoCloseable` + `TinyDBSession.openCursor(String sql)` / `openCursorPrepared(long stmtId, List<CellValue> params)`.
  - `tinydb-net/tinydb-protocol`: `OpCode.java`, `ProtocolMessage.java`, `ProtocolCodec.java`.
  - `tinydb-net/tinydb-server`: `TinyDBServer.java` (store per-`ClientSessionHolder` `Map<Long, TinyDBCursor> openCursors`, closed on `OPEN_DB` / disconnect / `CLOSE_CURSOR`).
  - `tdb-net/src/lib/tinydb-wire.ts`: add opcodes, builders, and decoders.

#### 2. Binary Wire Protocol Layout (Backwards-Compatible v1 Header `0x54 0x01`)
| OpCode | Hex | Direction | Payload Encoding (Big-Endian) |
| :--- | :--- | :--- | :--- |
| `QUERY_STREAM` | `0x11` | Request | `[u32 sql_len][utf8 sql][i32 batch_size]` |
| `FETCH_BATCH` | `0x12` | Request | `[i64 cursor_id][i32 batch_size]` |
| `CLOSE_CURSOR` | `0x13` | Request | `[i64 cursor_id]` |
| `STREAM_OPENED` | `0x8B` | Response | `[i64 cursor_id][u8 used_index][f64 elapsed_ms][u8 has_more][i32 num_cols][col_names...][i32 num_rows][cells...]` |
| `BATCH_DATA` | `0x8C` | Response | `[u8 has_more][i32 num_rows][cells...]` (column count matches `STREAM_OPENED`) |
| `CURSOR_CLOSED` | `0x8D` | Response | Empty (`0` bytes) |

- **Frame-size safety invariant:** Server stops accumulating rows into a batch once EITHER `rows.size() == batch_size` OR estimated encoded payload exceeds `4 MiB` (`4 * 1024 * 1024`), guaranteeing every `STREAM_OPENED` / `BATCH_DATA` frame stays well below `FrameCodec.MAX_PAYLOAD_LENGTH` (16 MiB) even for >16 MiB total result sets!

#### 3. Cursor Lifecycle & Invalidation Invariants
- Opening a cursor acquires a `TransactionManager` MVCC snapshot (or uses the session's active explicit transaction snapshot) and records the current `catalog_epoch_` counter on `Database`.
- Any DDL statement (`CREATE/DROP/ALTER TABLE`, `CREATE/DROP INDEX`) increments `Database::catalog_epoch_`.
- `fetch_cursor()` checks `cursor.catalog_epoch == db.catalog_epoch_`; if mismatched, closes the cursor and returns `ErrorCode::TxAborted` ("Cursor invalidated by concurrent schema change").
- Explicit `COMMIT` or `ROLLBACK` on the session closes all open cursors bound to that transaction.
- Exceeding `MAX_OPEN_CURSORS` (32) returns `ErrorCode::InvalidArgument`.

#### 4. Edge Cases & Verification Criteria
- **Edge cases:** `batch_size == 0` defaults to `1000`; cursor on a 0-row result returns `has_more = 0`, `num_rows = 0` on `STREAM_OPENED` and auto-closes; fetching past EOF returns `0` rows with `has_more = 0`; streaming a >20 MiB result set (e.g., 5,000 rows × 5 KB strings) succeeds cleanly across multiple `FETCH_BATCH` frames without hitting the 16 MiB frame limit.
- **Verification:**
  - C++ test `Phase4StreamingCursorExceeds16MiBAndHandlesInvalidation` in `tests/integration/sql_integration_test.cpp`.
  - Java test `streamingCursorTransfersOver20MiBResultSet` in `tinydb-net/tinydb-server/src/test/java/io/tinydb/server/TinyDBServerTest.java`.
  - Update `TinyDBEngineTest.java` `assertEquals(4, engine.abiVersion())`.
  - Run: `cmake --build cmake-build-debug -j 8 && ctest --test-dir cmake-build-debug --output-on-failure && mvn -B -f tinydb-net/pom.xml test && ./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit`

---

## Phase 5: Production JDBC Driver & Ecosystem Interoperability (Completed)

> **Goal:** Make `tinydb-jdbc` drop-in compatible with DBeaver, DataGrip, Flyway, Spring/Hibernate, and JVM apps, and add an optional PostgreSQL Wire Protocol v3 listener (`--pg-port`) for `psql`, Python, Node, Go, and Rust clients.

---

### Sub-Task 5.1a: JDBC URL Auth, Database Selection & Connection Properties — Done

#### 1. Target Files & Exact Signatures
- **Modify:**
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBDriver.java`
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBConnection.java`

```java
// In TinyDBDriver.java:
record ConnectionParams(
        String host,
        int port,
        String dbPath,           // nullable: extracted from /<path> after host:port
        String user,             // nullable
        String password,         // nullable
        int connectTimeoutMs,    // default 10_000
        int socketTimeoutMs,     // default 30_000
        int defaultFetchSize,    // default 0 (non-streaming); >0 enables QUERY_STREAM
        boolean ssl,             // default false (wired in Phase 6.1a)
        String sslTrustStore,    // nullable
        String sslTrustStorePassword // nullable
) {}

static ConnectionParams parseConnectionParams(String url, Properties info) throws SQLException;
```

#### 2. URL Contract & Handshake Sequence
- **Supported URL format:** `jdbc:tinydb://<host>[:<port>][/<dbPath>][?key1=val1&key2=val2]`
  - Query parameters are UTF-8 URL-decoded (`URLDecoder.decode`).
  - Precedence: `Properties info` overrides URL query parameters when both supply the same key.
  - Recognized keys: `user`, `password`, `connectTimeout`, `socketTimeout`, `fetchSize`, `ssl`, `sslTrustStore`, `sslTrustStorePassword`, `createIfMissing` (boolean, default `true`).
- **`TinyDBConnection.open(ConnectionParams params)` handshake:**
  1. Open TCP socket (or TLS `SSLSocket` when `params.ssl() == true`, implemented in Phase 6.1a; throw `SQLException("SSL not yet configured", "08001")` if `ssl=true` before 6.1a).
  2. If `params.user() != null && !params.user().isBlank()`: send `AuthRequest(user, password == null ? "" : password)`. On `ErrorResponse`, close socket and throw `SqlStateMapper.toSqlException(err)`.
  3. If `params.dbPath() != null && !params.dbPath().isBlank()`: send `OpenDbRequest(params.dbPath(), createIfMissing)`. On `ErrorResponse`, close socket and throw `SqlStateMapper.toSqlException(err)`.
  4. Implement `TinyDBDriver.getPropertyInfo(url, info)` returning `DriverPropertyInfo[]` for `user`, `password`, `connectTimeout`, `socketTimeout`, `fetchSize`, `ssl`.

#### 3. Edge Cases & Verification Criteria
- **Edge cases:** IPv6 literal hosts (`jdbc:tinydb://[::1]:9090/my.db?user=tdb`); percent-encoded passwords containing `&`, `=`, `%`; empty path (`jdbc:tinydb://localhost:9090/?user=tdb`) skips `OPEN_DB`; failed `AUTH` or `OPEN_DB` closes the underlying socket with no FD leak.
- **Verification:**
  - Add URL parsing + auth + DB-switching tests in `tinydb-net/tinydb-jdbc/src/test/java/io/tinydb/jdbc/TinyDBJdbcTest.java`.
  - Run: `mvn -B -f tinydb-net/pom.xml -pl tinydb-jdbc test`

---

### Sub-Task 5.1b: `TinyDBPreparedStatement`, Batch Execution & `getGeneratedKeys()` — Done

#### 1. Target Files & Exact Signatures
- **Create:**
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBPreparedStatement.java`
- **Modify:**
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBConnection.java` — implement `prepareStatement(String sql)`, `prepareStatement(String sql, int autoGeneratedKeys)`, `prepareStatement(String sql, int resultSetType, int resultSetConcurrency)`, plus package-private `prepareOnServer(String sql)`, `executePreparedOnServer(long stmtId, List<WireValue> params)`, `closePreparedOnServer(long stmtId)`.
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBStatement.java` — make non-`final` (or extract shared helper), implement `addBatch(String)`, `clearBatch()`, `executeBatch()`, `executeUpdate(String, int autoGeneratedKeys)`, `getGeneratedKeys()`.

#### 2. Parameter Mapping & Transaction/Locking Rules
- **1-based JDBC parameter index → 0-based `WireValue[]` slot:**
  - `setNull(idx, sqlType)` → `WireValue.NullValue.INSTANCE`
  - `setBoolean(idx, x)` → `WireValue.BoolValue(x)`
  - `setByte/Short/Int/Long(idx, x)` → `WireValue.IntValue(x)`
  - `setFloat/Double(idx, x)` → `WireValue.DoubleValue(x)`
  - `setBigDecimal(idx, x)` → `x == null ? NullValue : DoubleValue(x.doubleValue())`
  - `setString(idx, x)` → `x == null ? NullValue : StringValue(x)`
  - `setBytes(idx, x)` → `x == null ? NullValue : BlobValue(x)`
  - `setDate(idx, x)` → `x == null ? NullValue : DateValue((int) x.toLocalDate().toEpochDay())`
  - `setTimestamp(idx, x)` → `x == null ? NullValue : TimestampValue(x.toInstant().getEpochSecond() * 1_000_000L + x.toInstant().getNano() / 1_000L)`
  - `setObject(idx, x)` → dispatch on `null`, `Boolean`, `Byte/Short/Integer/Long`, `Float/Double/BigDecimal`, `String`, `byte[]`, `java.sql.Date`, `java.sql.Timestamp`, `LocalDate`, `Instant`.
- **Auto-commit & transaction state:** `executePreparedOnServer()` obeys the exact same `!autoCommit && !inExplicitTransaction` lazy `BEGIN;` rule as `executeSql()`, under `ioLock`.
- **`executeBatch()`:** Iterates queued commands/param lists in order; collects `int[] counts` (`SUCCESS_NO_INFO = -2` if result set, else affected row count). On first error, throws `BatchUpdateException(err.getMessage(), err.getSQLState(), err.getErrorCode(), partialCounts, err)`. Clears batch queue after execution.
- **`getGeneratedKeys()`:** When `Statement.RETURN_GENERATED_KEYS` is requested on an `INSERT` that does not already contain `RETURNING`, `TinyDBStatement`/`TinyDBPreparedStatement` appends ` RETURNING *` before execution; the returned `ResultSetResponse` is stored as `generatedKeysResultSet` while `executeUpdate()` returns `rs.rows().size()`.
- **Cleanup:** `TinyDBPreparedStatement.close()` sends `CloseStmtRequest(stmtId)` (best-effort if connection is still open).

#### 3. Edge Cases & Verification Criteria
- **Edge cases:** Out-of-range parameter index (`< 1` or `> paramCount`) throws `SQLException(..., "07009")`; unbound parameter before `execute*()` throws `SQLException(..., "07001")`; calling `close()` twice is idempotent; `clearParameters()` resets all slots to unbound.
- **Verification:**
  - Add tests in `TinyDBJdbcTest.java` covering `PreparedStatement` with all 9 types, `addBatch`/`executeBatch`, and `RETURN_GENERATED_KEYS` / `getGeneratedKeys()`.
  - Run: `mvn -B -f tinydb-net/pom.xml -pl tinydb-jdbc test`

---

### Sub-Task 5.1c: `TinyDBDatabaseMetaData` & Streamed `TinyDBResultSet` — Done

#### 1. Target Files & Exact Signatures
- **Create:**
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBDatabaseMetaData.java` (implements `java.sql.DatabaseMetaData`).
- **Modify:**
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBConnection.java` — implement `getMetaData()` returning `new TinyDBDatabaseMetaData(this)` and package-private `fetchSchemaInfo()`, `openStream(String sql, int batchSize)`, `fetchStreamBatch(long cursorId, int batchSize)`, `closeStream(long cursorId)`.
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBResultSet.java` — add streaming constructor `TinyDBResultSet(TinyDBStatement stmt, TinyDBConnection conn, ProtocolMessage.StreamOpenedResponse initial, int fetchSize)`.
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBStatement.java` — store `int fetchSize` (initialized from `connection.defaultFetchSize()`), honor `setFetchSize(int)` / `getFetchSize()`, and use `QUERY_STREAM` when `fetchSize > 0` on `SELECT` queries.

#### 2. `DatabaseMetaData` Contract (DBeaver / DataGrip / Flyway / ORM Compatibility)
- Product & Driver identity: `getDatabaseProductName() = "TinyDB"`, `getDatabaseProductVersion() = "0.1.0"`, `getDriverName() = "TinyDB JDBC Driver"`, `getDriverVersion() = "0.1.0"`, `getJDBCMajorVersion() = 4`, `getJDBCMinorVersion() = 3`, `getIdentifierQuoteString() = "\""`, `supportsTransactions() = true`, `supportsSavepoints() = true`, `supportsTransactionIsolationLevel(READ_COMMITTED | REPEATABLE_READ | SERIALIZABLE) = true`.
- Catalog/Schema introspection (all return in-memory `TinyDBResultSet` built from `SchemaInfoRequest`):
  - `getCatalogs()`: 1 row `TABLE_CAT = "default"`.
  - `getSchemas()`: 1 row `TABLE_SCHEM = "public"`, `TABLE_CATALOG = "default"`.
  - `getTableTypes()`: 1 row `TABLE_TYPE = "TABLE"`.
  - `getTables(catalog, schemaPattern, tableNamePattern, types)`: standard 10 JDBC columns (`TABLE_CAT`, `TABLE_SCHEM`, `TABLE_NAME`, `TABLE_TYPE`, `REMARKS`, ...), filtering by SQL `LIKE` pattern on `tableNamePattern`.
  - `getColumns(catalog, schemaPattern, tableNamePattern, columnNamePattern)`: standard 24 JDBC columns (`TABLE_NAME`, `COLUMN_NAME`, `DATA_TYPE`, `TYPE_NAME`, `COLUMN_SIZE`, `NULLABLE`, `ORDINAL_POSITION`, `IS_NULLABLE`, ...).
  - `getPrimaryKeys(catalog, schema, table)`: standard 6 JDBC columns (`TABLE_NAME`, `COLUMN_NAME`, `KEY_SEQ`, `PK_NAME`).
  - `getIndexInfo(catalog, schema, table, unique, approximate)`: standard 13 JDBC columns (`TABLE_NAME`, `NON_UNIQUE`, `INDEX_NAME`, `TYPE = tableIndexOther`, `ORDINAL_POSITION`, `COLUMN_NAME`, `ASC_OR_DESC = "A"`).
  - `getTypeInfo()`: returns rows for `INT64`, `DOUBLE`, `VARCHAR`, `BOOL`, `BLOB`, `TIMESTAMP`, `DATE`, `JSON`.

#### 3. Streaming `TinyDBResultSet` State Machine
- Maintains `List<List<WireValue>> currentBatch`, `int batchCursor`, `long cursorId`, `boolean hasMore`, `int fetchSize`.
- In `next()`: if `batchCursor + 1 < currentBatch.size()`, advance `batchCursor` and return `true`; else if `hasMore`, call `conn.fetchStreamBatch(cursorId, fetchSize)`, replace `currentBatch`, update `hasMore`, reset `batchCursor = 0`, return `!currentBatch.isEmpty()`; else return `false`.
- In `close()`: if `cursorId > 0 && hasMore`, send best-effort `conn.closeStream(cursorId)` and set `hasMore = false`.

#### 4. Edge Cases & Verification Criteria
- **Edge cases:** `tableNamePattern == null` or `"%"` matches all tables; `types` containing only `"VIEW"` returns 0 rows; closing a streamed `ResultSet` mid-stream releases the server-side cursor immediately.
- **Verification:**
  - Add `DatabaseMetaData` and streamed `ResultSet` (`setFetchSize(50)` over 500 rows) tests in `TinyDBJdbcTest.java`.
  - Run: `mvn -B -f tinydb-net/pom.xml test`

---

### Sub-Task 5.2a: Optional PostgreSQL Wire Protocol v3 Adapter (`--pg-port`) — Done

#### 1. Target Files & Exact Signatures
- **Create:**
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/pg/PgTypeOid.java`
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/pg/PgWireCodec.java`
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/pg/PgWireServer.java`
- **Modify:**
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/ServerConfig.java` — add `int pgPort` (default `0` = disabled; add convenience constructors keeping existing 5-arg constructor working).
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/ServerMain.java` — add `--pg-port <port>` CLI flag and start/close `PgWireServer` alongside `TinyDBServer`.

#### 2. PostgreSQL Wire v3 Protocol Contract
- **Startup & Auth:**
  - Client sends `[i32 len][i32 code]`.
  - If `code == 80877103` (`SSLRequest`): reply single byte `'N'` (no SSL) and read next startup packet.
  - If `code == 196608` (Protocol `3.0`): parse null-terminated `key\0val\0...\0` map (`user`, `database`).
  - If auth is required on server: send `AuthenticationCleartextPassword` (`'R'`, len=8, authType=3), wait for `PasswordMessage` (`'p'`), verify via `MasterAuthStore` / `TinyDBSession.authenticate()`.
  - Send `AuthenticationOk` (`'R'`, len=8, authType=0), `ParameterStatus` (`'S'`) for `server_version=15.0 (TinyDB)`, `client_encoding=UTF8`, `DateStyle=ISO, MDY`, `BackendKeyData` (`'K'`, pid, secret), and `ReadyForQuery` (`'Z'`, `'I'`).
- **Simple Query (`'Q'`):**
  - Read null-terminated SQL string. If empty/whitespace, emit `EmptyQueryResponse` (`'I'`) + `ReadyForQuery`.
  - Execute on bound `TinyDBSession`.
  - On result set: emit `RowDescription` (`'T'`, per-column name, OID, format=0 text), `DataRow` (`'D'`, per-column `-1` for NULL or UTF-8 text bytes), `CommandComplete` (`'C'`, `"SELECT " + rows.size()`).
  - On update: emit `CommandComplete` (`'C'`, `"INSERT 0 " + n` / `"UPDATE " + n` / `"DELETE " + n` / `"OK"`).
  - On error: emit `ErrorResponse` (`'E'`, `'S'="ERROR"`, `'C'=SqlStateMapper.toSqlState(code)`, `'M'=msg`, `'\0'`).
  - Always finish with `ReadyForQuery` (`'Z'`, `'T'` if `session.inTransaction()` else `'I'`).
- **Extended Query (`'P'` Parse, `'B'` Bind, `'D'` Describe, `'E'` Execute, `'C'` Close, `'S'` Sync):**
  - `'P'` Parse: `[stmtName\0][sql\0][i16 numParamTypes][i32 oids...]` → call `session.prepare(sql)`, store in connection map `namedStmts`, emit `ParseComplete` (`'1'`).
  - `'B'` Bind: `[portalName\0][stmtName\0][i16 paramFmts...][i16 numParams][paramVals...][i16 resFmts...]` → decode text/binary params into `List<CellValue>`, store portal, emit `BindComplete` (`'2'`).
  - `'D'` Describe: `'S'`/`'P'` + name → emit `ParameterDescription` (`'t'`) / `NoData` (`'n'`).
  - `'E'` Execute: `[portalName\0][i32 maxRows]` → call `session.executePrepared(stmtId, params)`, emit `RowDescription` + `DataRow`s + `CommandComplete`.
  - `'C'` Close: `'S'`/`'P'` + name → call `session.closePrepared(stmtId)`, emit `CloseComplete` (`'3'`).
  - `'S'` Sync: emit `ReadyForQuery` (`'Z'`).
  - `'X'` Terminate: close session and socket cleanly.
- **Exact `PgTypeOid` Mapping:**
  | TinyDB `DataType` | PostgreSQL OID | Text Wire Format |
  | :--- | :--- | :--- |
  | `INT64` | `20` (`INT8`) | Decimal string |
  | `DOUBLE` | `701` (`FLOAT8`) | Decimal string |
  | `VARCHAR` | `25` (`TEXT`) | Raw UTF-8 |
  | `BOOL` | `16` (`BOOL`) | `"t"` / `"f"` |
  | `BLOB` | `17` (`BYTEA`) | `"\\x" + hex` |
  | `TIMESTAMP` | `1114` (`TIMESTAMP`) | `"YYYY-MM-DD HH:MM:SS[.ffffff]"` |
  | `DATE` | `1082` (`DATE`) | `"YYYY-MM-DD"` |
  | `JSON` | `114` (`JSON`) | Raw JSON UTF-8 |
  | `NULL` | `25` (`TEXT`) | Length `-1` |

#### 3. Edge Cases & Verification Criteria
- **Edge cases:** `psql` sends `SET client_encoding ...` or `SELECT version()` on startup — handle gracefully without closing connection; error during Extended Query pipeline ignores messages until `'S'` (Sync) per PostgreSQL spec; `pgPort == 0` starts zero extra sockets/threads.
- **Verification:**
  - Add JUnit test `PgWireServerTest` in `tinydb-net/tinydb-server/src/test/java/io/tinydb/server/pg/PgWireServerTest.java` driving raw PG v3 Startup, Simple Query, Extended Query (`Parse`/`Bind`/`Execute`/`Sync`), `BEGIN`/`COMMIT`, and `Terminate`.
  - Run: `mvn -B -f tinydb-net/pom.xml test`

---

## Phase 6: End-to-End Security & Deployment Footprint (Completed)

> **Goal:** Encrypt data in transit (TLS 1.3), encrypt data at rest (zero-dependency AES-256-GCM page + WAL encryption), shrink container footprint with `jlink`, and add a native single-binary C++23 `tinydb serve` mode.

---

### Sub-Task 6.1a: TLS 1.3 on Binary TCP Wire Protocol (Java Server, JDBC & Next.js) — Done

#### 1. Target Files & Exact Signatures
- **Create:**
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/TlsContextFactory.java`
- **Modify:**
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/ServerConfig.java` — add `Path tlsCertPath`, `Path tlsKeyPath`, `boolean requireTls` (defaults `null, null, false`).
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/ServerMain.java` — add `--tls-cert <pem>`, `--tls-key <pkcs8-pem>`, `--require-tls`.
  - `tinydb-net/tinydb-server/src/main/java/io/tinydb/server/TinyDBServer.java` — when `tlsCertPath != null && tlsKeyPath != null`, create `SSLServerSocket` via `TlsContextFactory.createServerContext(cert, key)` with `setEnabledProtocols(new String[]{"TLSv1.3"})`. If `requireTls && (tlsCertPath == null || tlsKeyPath == null)`, throw `IllegalArgumentException` at startup (fail-closed!).
  - `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBConnection.java` — when `params.ssl() == true`, wrap socket with `SSLSocketFactory` (using `sslTrustStore` / `sslTrustStorePassword` if provided, else JVM default `TrustManager`), enforce `TLSv1.3`, and call `startHandshake()`.
  - `tdb-net/src/lib/session-pool.ts` — in `openTcpSocket()`, when `process.env.TINYDB_TLS === "true"`, use `tls.connect({ host, port, minVersion: "TLSv1.3", ca: readCaIfSet, rejectUnauthorized: process.env.TINYDB_TLS_REJECT_UNAUTHORIZED !== "false" })`.

```java
// TlsContextFactory.java
public final class TlsContextFactory {
    // Loads X.509 certificate chain PEM and unencrypted PKCS#8 private key PEM (RSA or EC)
    // using only standard JDK java.security APIs (zero external dependencies).
    public static SSLContext createServerContext(Path certPemPath, Path keyPemPath)
            throws GeneralSecurityException, IOException;
}
```

#### 2. Edge Cases & Verification Criteria
- **Edge cases:** Plaintext TCP client connecting to TLS-enabled server fails cleanly on handshake without crashing accept loop; `--require-tls` without `--tls-cert`/`--tls-key` refuses to start; expired/malformed PEM fails fast at startup with clear message; TLS 1.2 clients are rejected (`TLSv1.3` only).
- **Verification:**
  - Add JUnit test `tls13EndToEndServerAndJdbcConnection` in `TinyDBJdbcTest.java` generating a temporary self-signed cert/key via `keytool` (or pre-baked test PKCS#8 PEM in test resources), starting `TinyDBServer` with TLS 1.3, and connecting via `jdbc:tinydb://127.0.0.1:<port>?ssl=true&sslTrustStore=...`.
  - Run: `mvn -B -f tinydb-net/pom.xml test && ./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit`

---

### Sub-Task 6.2a: Zero-Dependency AES-256-GCM Primitive in `crypto` — Done

#### 1. Target Files & Exact Signatures
- **Modify:**
  - `include/tinydb/common/crypto.hpp`, `src/common/crypto.cpp`

```cpp
// Additions to include/tinydb/common/crypto.hpp
namespace tinydb::crypto {

inline constexpr std::size_t kAes256KeySize = 32;
inline constexpr std::size_t kGcmNonceSize  = 12;
inline constexpr std::size_t kGcmTagSize    = 16;

using Aes256Key = std::array<uint8_t, kAes256KeySize>;
using GcmNonce  = std::array<uint8_t, kGcmNonceSize>;
using GcmTag    = std::array<uint8_t, kGcmTagSize>;

// Encrypts plaintext in-place or into ciphertext (ciphertext.size() == plaintext.size()).
// Writes 16-byte authentication tag into out_tag.
void aes256_gcm_encrypt(const Aes256Key& key,
                        const GcmNonce& nonce,
                        std::span<const uint8_t> aad,
                        std::span<const uint8_t> plaintext,
                        std::span<uint8_t> ciphertext,
                        GcmTag& out_tag) noexcept;

// Decrypts ciphertext into plaintext and verifies expected_tag in constant time.
// Returns false (and zeroes plaintext buffer) if authentication fails.
[[nodiscard]] bool aes256_gcm_decrypt(const Aes256Key& key,
                                      const GcmNonce& nonce,
                                      std::span<const uint8_t> aad,
                                      std::span<const uint8_t> ciphertext,
                                      const GcmTag& expected_tag,
                                      std::span<uint8_t> plaintext) noexcept;

} // namespace tinydb::crypto
```

#### 2. Algorithms & Invariants
- Implement standard FIPS-197 AES-256 (14 rounds, 240-byte expanded key schedule, `SubBytes`/`ShiftRows`/`MixColumns`/`AddRoundKey`).
- Implement NIST SP 800-38D GCM:
  - Hash subkey `H = AES_K(0^128)`.
  - Initial counter block `J0 = nonce || 0x00000001` (for 96-bit nonce).
  - GCTR encryption using counter starting at `inc32(J0)`.
  - GHASH over `GF(2^128)` with reduction polynomial `R = 0xE1000000000000000000000000000000` over `aad || pad0 || ciphertext || pad0 || u64_be(aad_bits) || u64_be(ct_bits)`.
  - Tag `T = GHASH ^ AES_K(J0)`.
- `aes256_gcm_decrypt()` MUST compare tags via `constant_time_equals()` BEFORE returning `true`, and zero `plaintext` on mismatch.

#### 3. Edge Cases & Verification Criteria
- **Edge cases:** Empty plaintext with non-empty AAD (GMAC); empty AAD with non-empty plaintext; non-16-byte-multiple lengths (1, 15, 17, 4096 bytes); single-bit flip in ciphertext, AAD, nonce, or tag must return `false`.
- **Verification:**
  - Add NIST SP 800-38D AES-256-GCM Known-Answer Test (KAT) vectors (Test Cases 13, 14, 15, 16) in `tests/unit/auth_test.cpp`.
  - Run: `cmake --build cmake-build-debug -j 8 && ctest --test-dir cmake-build-debug -R CryptoAuthTest --output-on-failure`

---

### Sub-Task 6.2b: Transparent Page-Level & WAL Encryption at Rest — Done

#### 1. Target Files & Exact Signatures
- **Modify:**
  - `include/tinydb/common/config.hpp` — add `inline constexpr uint32_t DB_ENC_MAGIC = 0x54444245U;` (`"TDBE"`), `inline constexpr uint32_t WAL_ENC_MAGIC = 0x54574531U;` (`"TWE1"`), and `std::string encryption_key;` to `Config`.
  - `include/tinydb/storage/disk_manager.hpp`, `src/storage/disk_manager.cpp` — accept `std::string_view encryption_key = {}` in `DiskManager::open(...)`; transparently encrypt/decrypt pages in `read_page()`/`write_page()` and WAL frames in `append_wal()`/`read_wal()`.
  - `src/database.cpp` — pass `cfg.encryption_key` to `DiskManager::open()`.
  - `include/tinydb/c_api.h`, `src/c_api.cpp` — add `tinydb_open_encrypted(const char* db_path, const char* encryption_key, tinydb_handle_t** out_handle, char** out_err);` (no ABI break to existing `tinydb_open`).
  - `tinydb-net/tinydb-native`: bind `tinydb_open_encrypted` in `NativeBindings.java`, add `TinyDBEngine.open(Path dbPath, String encryptionKey)`.
  - `tinydb-net/tinydb-server`: support `--encryption-key-env <ENV_VAR>` in `ServerMain.java` (read key from environment variable, never CLI plaintext arg).

#### 2. On-Disk Encrypted File & WAL Layouts
- **Encrypted `.db` File Layout (`DB_ENC_MAGIC = "TDBE"`):**
  - **File Header (bytes `0..4095`, 4,096 bytes unencrypted metadata):**
    | Offset | Size | Field |
    | :--- | :--- | :--- |
    | `0` | 4 B | `magic = 0x54444245` (`"TDBE"`) |
    | `4` | 2 B | `enc_version = 1` |
    | `6` | 2 B | `cipher_id = 1` (AES-256-GCM) |
    | `8` | 4 B | `kdf_iterations = 100000` (PBKDF2-HMAC-SHA256) |
    | `12` | 16 B | `kdf_salt` (CSPRNG `crypto::random_bytes(16)`) |
    | `28` | 12 B | `verify_nonce` |
    | `40` | 16 B | `verify_ciphertext` (encrypting `"TINYDB_KEY_CHECK"`) |
    | `56` | 16 B | `verify_tag` |
    | `72` | 4024 B | Zero-padded reserved |
  - **Encrypted Physical Page Slot (4,128 bytes per logical 4,096-byte `PageID p`):**
    - Physical file offset = `4096 + static_cast<uint64_t>(p) * 4128`.
    - Layout: `[nonce (12 B, CSPRNG per write)][ciphertext (4096 B)][gcm_tag (16 B)][reserved (4 B = 0)]`.
    - AAD = `u32_le(p) || "TDBP"` (8 bytes) — prevents cross-page substitution/replay!
    - `num_pages_ = (file_size - 4096) / 4128`.
- **Encrypted `.wal` File Layout:**
  - When `DiskManager` is encrypted, every `append_wal(chunk)` wraps the WAL bytes in an authenticated frame:
    - `[magic "TWE1" (4 B)][u32_le payload_len][nonce (12 B)][ciphertext (payload_len B)][gcm_tag (16 B)]`
    - AAD = `u64_le(wal_file_offset) || "TDBW"` (12 bytes).
  - `read_wal()` decrypts sequential frames until EOF; a torn tail frame (partial write at crash) stops cleanly just like plaintext WAL tail tolerance!
- **Backwards Compatibility:**
  - Opening an existing `"TDB1"` plaintext file with empty `encryption_key` works identically to Phases 1–3.
  - Opening an existing `"TDBE"` file with empty or wrong `encryption_key` fails immediately at `DiskManager::open()` with `ErrorCode::PermissionDenied`.
  - Opening an existing `"TDB1"` plaintext file with a non-empty `encryption_key` fails with `ErrorCode::InvalidArgument` (prevents silent corruption).

#### 3. Edge Cases & Verification Criteria
- **Edge cases:** Fresh random 12-byte nonce on EVERY page write (never reuse nonce under same key); tamper 1 byte of page ciphertext or swap page 1 and page 2 on disk → `read_page()` returns `ErrorCode::CorruptPage`; ARIES crash recovery (`simulate_crash()` + reopen with same key) replays encrypted WAL and recovers committed rows; `Config::read_only = true` works on encrypted DBs.
- **Verification:**
  - Add recovery tests `Phase6EncryptedDbRoundTripCrashRecoveryAndTamperDetection` in `tests/recovery/recovery_test.cpp`.
  - Run: `cmake --build cmake-build-debug -j 8 && ctest --test-dir cmake-build-debug -R Phase6Encrypted --output-on-failure`

---

### Sub-Task 6.3a: `jlink` Minimal Java 25 JRE & Split Container Images — Done

#### 1. Target Files & Exact Changes
- **Modify:** `Dockerfile`
  - In `java-builder` stage, add:
    ```dockerfile
    RUN jlink \
      --add-modules java.base,java.logging,java.sql,java.naming,java.security.jgss,jdk.crypto.ec \
      --strip-debug --no-man-pages --no-header-files --compress=zip-6 \
      --output /opt/jre-minimal
    ```
  - Change Stage 4 base from `eclipse-temurin:25-jre` to `debian:bookworm-slim` (installing only `libstdc++6 ca-certificates`), copy `/opt/jre-minimal` from `java-builder`, and set `ENV PATH="/opt/jre-minimal/bin:${PATH}"`.
- **Create:** `Dockerfile.server`
  - Headless server-only image (`native-builder` + `java-builder` with `jlink` → `debian:bookworm-slim`, no Node.js or Next.js), entrypoint `java --enable-native-access=ALL-UNNAMED -jar /opt/tinydb/tinydb-server.jar --db /data/tinydb.db --host 0.0.0.0 --port 9090`.

#### 2. Verification Criteria
- Verify `docker build -f Dockerfile -t tinydb-studio:slim .` and `docker build -f Dockerfile.server -t tinydb-server:slim .` succeed, `java --version` works inside the image, and image size drops substantially vs full Temurin JRE.

---

### Sub-Task 6.3b: Native C++23 `tinydb serve` Single-Binary TCP Server Mode — Done

#### 1. Target Files & Exact Signatures
- **Create:**
  - `include/tinydb/server/wire_server.hpp`, `src/server/wire_server.cpp` (register in `CMakeLists.txt` `tinydb_core`).
- **Modify:**
  - `main.cpp` — add `tinydb serve <db_path> [--host 127.0.0.1] [--port 9090] [--max-connections 64]` subcommand dispatching to `tinydb::server::WireServer`.

```cpp
// include/tinydb/server/wire_server.hpp
namespace tinydb::server {

struct WireServerConfig {
    std::string host{"127.0.0.1"};
    uint16_t port{9090};
    std::size_t max_connections{64};
    uint32_t socket_timeout_ms{30000};
    std::string encryption_key;
};

class WireServer {
public:
    WireServer(std::shared_ptr<Database> db, WireServerConfig config);
    ~WireServer();

    WireServer(const WireServer&) = delete;
    WireServer& operator=(const WireServer&) = delete;

    [[nodiscard]] Result<void> start();
    void stop();
    [[nodiscard]] uint16_t bound_port() const noexcept { return bound_port_.load(); }
    [[nodiscard]] bool is_running() const noexcept { return running_.load(); }

private:
    void accept_loop();
    void handle_client(int client_fd);

    std::shared_ptr<Database> db_;
    WireServerConfig config_;
    std::atomic<bool> running_{false};
    std::atomic<uint16_t> bound_port_{0};
    std::atomic<std::size_t> active_connections_{0};
    int listen_fd_{-1};
    std::thread accept_thread_;
};

} // namespace tinydb::server
```

#### 2. Wire Protocol & Concurrency Contract
- Speaks the **exact** 7-byte TinyDB Binary Wire Protocol v1 (`[0x54][0x01][opCode][i32_be len][payload]`, `MAX_PAYLOAD_LENGTH = 16 MiB`).
- Supported opcodes: `PING (0x01)`, `QUERY (0x02)`, `CHECKPOINT (0x03)`, `CLOSE (0x04)`, `SCHEMA_INFO (0x09)`, `PREPARE_STMT (0x0E)`, `EXEC_PREPARED (0x0F)`, `CLOSE_STMT (0x10)`, `QUERY_STREAM (0x11)`, `FETCH_BATCH (0x12)`, `CLOSE_CURSOR (0x13)`.
- Each accepted client spawns a detached worker thread (bounded by `active_connections_ < config_.max_connections`) owning an independent `std::unique_ptr<Session>` from `db_->create_session()`.
- Graceful `SIGINT`/`SIGTERM` or `stop()` closes `listen_fd_`, joins `accept_thread_`, and aborts any open client transactions cleanly via `~Session()`.

#### 3. Edge Cases & Verification Criteria
- **Edge cases:** `port = 0` binds an ephemeral OS port readable via `bound_port()`; invalid magic/version or payload > 16 MiB sends `ERROR (0xFF)` and closes the socket; exceeding `max_connections` immediately sends `ERROR` and closes; abrupt client disconnect aborts uncommitted transactions via `~Session()`.
- **Verification:**
  - Add C++ integration test `Phase6NativeWireServerServesConcurrentClients` in `tests/integration/sql_integration_test.cpp` (connects via POSIX loopback socket, sends `PING`, `QUERY`, `PREPARE_STMT`/`EXEC_PREPARED`, `QUERY_STREAM`/`FETCH_BATCH`, `CLOSE`).
  - Run: `cmake --build cmake-build-debug -j 8 && ctest --test-dir cmake-build-debug --output-on-failure`

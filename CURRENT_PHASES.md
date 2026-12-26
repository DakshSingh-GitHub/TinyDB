# TinyDB — Current Execution Specification: Phase 9 (SQL Surface Completeness)

> **Strict Agent Contract:** This document is the **authoritative, step-by-step execution specification** for **Phase 9: Closing the Remaining SQL Surface Gaps** (`UNION`/`INTERSECT`/`EXCEPT`, `VIEW`s, Window Functions `OVER(...)`, Correlated Subqueries, `AUTO_INCREMENT`/`SERIAL`, `NUMERIC(p, s)`, `UUID`, `TRIGGER`s, and Full-Text Search `FTS`).
>
> **Mandatory Execution Rules:**
> 1. **Execute strictly in order:** `9.1 → 9.2 → 9.3 → 9.4`. Do **not** skip ahead or merge sub-tasks before the current sub-task's verification gate passes 100%.
> 2. **Zero warnings & zero regressions:** Every build must compile cleanly with `-Wall -Wextra -Wpedantic -Wconversion -Wshadow` (no new warnings). All C++ tests (`ctest --test-dir build/release --output-on-failure`), Java Maven tests (`mvn -B -f tinydb-net/pom.xml clean test`), and Next.js typechecks (`./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit`) must remain 100% green.
> 3. **Backward compatibility invariant:** Existing plaintext (`TDB1` v1/v2) and encrypted (`TDBE` v1) `.db` and `.wal` files — including existing `TDB3` catalog metadata tails — must remain readable without data loss. Any new catalog metadata MUST be appended under a backward-compatible **`TDB4`** magic tail.
> 4. **ABI synchronization rule:** Sub-tasks `9.1`, `9.2`, and `9.3` MUST NOT break `TINYDB_ABI_VERSION = 4` (`sizeof(tinydb_cell_t) == 40`, `sizeof(tinydb_result_t) == 72`). Sub-task `9.4` adds `DataType::NUMERIC (9)` and `DataType::UUID (10)` and bumps `TINYDB_ABI_VERSION = 5` across C ABI, Java FFM (`NativeBindings.EXPECTED_ABI_VERSION = 5`), wire protocol, JDBC, and Next.js (`tdb-net`) in lockstep while keeping `sizeof(tinydb_cell_t) == 40`.
> 5. **Zero external runtime dependencies:** Do not introduce any third-party libraries into `tinydb_core`. Use only standard C++23 and OS primitives.
> 6. **Update the Completion Table:** Fill in the Phase 9 Progress & Verification Table at the bottom of this file as each sub-task's gate passes.

---

## Baseline (Post-Phase 7 & 8, Commit `c7bc71c`, Cloud Run `tinydb-studio-00025-6tt`)

- **C++23 (`build/release`):** 92/92 tests passing
- **Java 25 (`tinydb-net`):** 33/33 tests passing (`TINYDB_ABI_VERSION = 4`)
- **Next.js 15 (`tdb-net`):** 0 TypeScript errors
- **Release Throughput (`./build/release/tinydb_bench`, `-O3`, `sync_on_commit = false`):**
  - Sequential Inserts (10k): **297,713 ops/s**
  - Indexed Point Lookups (5k): **322,386 ops/s** (Prepared: **221,619 ops/s**)
  - Indexed Range Scans (25 rows): **77,768 ops/s**
  - Transactional Point Updates (2k): **108,211 ops/s**
  - 50k Analytical Scan + Filter + `GROUP BY` (Vectorized): **24.16 ms**

---

# PHASE 9: Closing the Remaining SQL Surface Gaps

---

## Sub-Task 9.1: Set Operations (`UNION [ALL]`, `INTERSECT`, `EXCEPT`) & `VIEW`s

### Why
Application queries, reporting dashboards, and migration scripts frequently combine result sets with `UNION` / `INTERSECT` / `EXCEPT` and encapsulate reusable queries behind `CREATE VIEW`.

### Step 9.1.1 — Lexer, AST & Parser for Set Operations
- **Files:** `include/tinydb/query/lexer.hpp`, `src/query/lexer.cpp`, `include/tinydb/query/ast.hpp`, `include/tinydb/query/parser.hpp`, `src/query/parser.cpp`
- **Exact Requirements:**
  - Add keywords: `KW_UNION`, `KW_INTERSECT`, `KW_EXCEPT`, `KW_ALL`, `KW_VIEW`, `KW_REPLACE` (keep `REPLACE` context-sensitive or keyword-safe so column names aren't broken if needed).
  - Add `SetOpKind` (`UNION`, `UNION_ALL`, `INTERSECT`, `INTERSECT_ALL`, `EXCEPT`, `EXCEPT_ALL`) and `struct SetOpClause { SetOpKind op; std::unique_ptr<SelectStmt> rhs; };` on `SelectStmt` (or chained `std::vector<SetOpClause> set_ops;` evaluated left-to-right, with `ORDER BY` / `LIMIT` / `OFFSET` on the final compound statement applying to the combined result).
  - Parse `SELECT ... UNION [ALL] SELECT ... [INTERSECT [ALL] ...] [EXCEPT [ALL] ...] [ORDER BY ...] [LIMIT ...] [OFFSET ...]`.

### Step 9.1.2 — `SetOpExecutor` Implementation
- **Files:** `include/tinydb/query/executor.hpp`, `src/query/executor.cpp`
- **Exact Requirements:**
  - Implement `SetOpExecutor`:
    - Validates left and right queries produce the **same column count** (returning `ErrorCode::SemanticError` on mismatch).
    - Output column names come from the leftmost `SELECT`.
    - `UNION ALL`: streams left then right with zero deduplication.
    - `UNION`: hash-deduplicates rows using `serialize_tuple_key()` (preserving order of first appearance).
    - `INTERSECT` / `INTERSECT ALL`: builds multiset/set on right, emits matching rows from left (respecting multiplicity for `ALL`, deduplicating otherwise).
    - `EXCEPT` / `EXCEPT ALL`: builds multiset/set on right, emits left rows not present in right (decrementing multiplicity for `ALL`, deduplicating otherwise).
  - Ensure `QueryEngine::try_execute_vectorized()` and `try_compile_select_plan()` skip compound queries (`!stmt.set_ops.empty()`).

### Step 9.1.3 — Persistent `VIEW`s (`CREATE [OR REPLACE] VIEW`, `DROP VIEW`)
- **Files:** `include/tinydb/query/ast.hpp`, `src/query/parser.cpp`, `include/tinydb/query/catalog.hpp`, `src/query/catalog.cpp`, `src/query/executor.cpp`, `src/database.cpp`, `src/common/auth.cpp`, `src/c_api.cpp`, `tinydb-net/tinydb-jdbc/src/main/java/io/tinydb/jdbc/TinyDBDatabaseMetaData.java`
- **Exact Requirements:**
  - Add `CreateViewStmt { std::string view_name; std::string select_sql; bool or_replace{false}; bool if_not_exists{false}; }` and `DropViewStmt { std::string view_name; bool if_exists{false}; }`.
  - Add `struct ViewInfo { std::string name; std::string select_sql; };` to `Catalog` (`create_view`, `drop_view`, `get_view`, `list_views`).
  - Persist views in Page 0's catalog payload using a backward-compatible **`TDB4`** metadata tail (appended after `TDB3` if present; existing v1/v2/`TDB3` files load cleanly with 0 views).
  - Require exclusive `schema_latch_` and privileged/DDL auth (`auth::authorize_statement`) for `CreateViewStmt` / `DropViewStmt`.
  - In `QueryEngine::build_select_executor()`: when a `FROM` or `JOIN` table name is not a base table or CTE, check `catalog_->get_view(name)`, re-parse `view->select_sql`, and expand it as a derived table (with cycle detection up to depth 16 so recursive view definitions return `ErrorCode::SemanticError` cleanly).
  - Include `"views": [{"name": "...", "sql": "..."}]` in `tinydb_schema_json` (`src/c_api.cpp`) and expose views when `"VIEW"` is requested in `TinyDBDatabaseMetaData.getTables()`.
  - Preserve views across `VACUUM FULL` in `Database::vacuum_full_locked()`.

### Gate 9.1 (MANDATORY before 9.2)
1. Add integration test `Phase9SetOperationsAndViewsPersistence` in `tests/integration/sql_integration_test.cpp` covering `UNION`, `UNION ALL`, `INTERSECT`, `EXCEPT`, `ORDER BY`/`LIMIT` on compound queries, `CREATE [OR REPLACE] VIEW`, nested views, view cycle rejection, reopen persistence, and `VACUUM FULL` preservation.
2. Add JDBC metadata test verifying `getTables(..., new String[]{"VIEW"})` returns created views.
3. Run:
   ```bash
   cmake --build build/release -j 8
   ctest --test-dir build/release --output-on-failure
   mvn -B -f tinydb-net/pom.xml test
   ```

---

## Sub-Task 9.2: Window Functions (`OVER (...)`)

### Why
Analytical and UI pagination queries rely on `ROW_NUMBER()`, `RANK()`, `DENSE_RANK()`, `LAG()`/`LEAD()`, and running `SUM()`/`AVG()`/`COUNT()` over partitions.

### Step 9.2.1 — Lexer, AST & Parser for `OVER (...)`
- **Files:** `include/tinydb/query/lexer.hpp`, `src/query/lexer.cpp`, `include/tinydb/query/ast.hpp`, `src/query/parser.cpp`
- **Exact Requirements:**
  - Add keywords: `KW_OVER`, `KW_PARTITION` (or context-sensitive identifier `"partition"` inside `OVER (...)` to avoid breaking columns named `partition`).
  - Add `struct WindowSpec { std::vector<ExprPtr> partition_by; std::vector<OrderByItem> order_by; };` and `std::optional<WindowSpec> window_spec;` on `FunctionCallExpr`.
  - Parse `func(args...) OVER ([PARTITION BY expr, ...] [ORDER BY expr [ASC|DESC], ...])` in `Parser::parse_primary()`.

### Step 9.2.2 — `WindowExecutor` Implementation
- **Files:** `include/tinydb/query/executor.hpp`, `src/query/executor.cpp`
- **Exact Requirements:**
  - Detect window functions in `SELECT` list (skip vectorized fast path when window functions are present).
  - Implement `WindowExecutor`:
    - Materializes input rows (runs after `WHERE` and `GROUP BY`/`HAVING`, before final `Project` / `DISTINCT` / `ORDER BY` / `LIMIT`).
    - For each distinct `(partition_by, order_by)` window specification:
      - Groups rows by evaluated `partition_by` keys (single partition if empty) and sorts each partition by `order_by` keys (stable sort).
      - Computes:
        - `ROW_NUMBER()` → 1-based `int64_t`
        - `RANK()` → 1-based `int64_t` with gaps on ties
        - `DENSE_RANK()` → 1-based `int64_t` without gaps on ties
        - `LAG(expr [, offset [, default]])` and `LEAD(expr [, offset [, default]])`
        - `FIRST_VALUE(expr)` and `LAST_VALUE(expr)`
        - Running / partition-wide `COUNT(*)`, `COUNT(expr)`, `SUM(expr)` (with checked `INT64` overflow), `AVG(expr)`, `MIN(expr)`, `MAX(expr)` (when `ORDER BY` is present, frame is `UNBOUNDED PRECEDING TO CURRENT ROW` with peer grouping; when `ORDER BY` is absent, frame is the entire partition).
    - Appends computed window columns to an extended schema so downstream `ProjectExecutor` and `ORDER BY` reference them seamlessly.

### Gate 9.2 (MANDATORY before 9.3)
1. Add integration test `Phase9WindowFunctionsPartitionRankLagRunningAgg` in `tests/integration/sql_integration_test.cpp` verifying `ROW_NUMBER`, `RANK`, `DENSE_RANK` (including ties), `LAG`/`LEAD` with custom offset & default, `FIRST_VALUE`/`LAST_VALUE`, running `SUM`/`AVG`/`COUNT`, empty `OVER ()`, and `NULL` handling.
2. Run:
   ```bash
   cmake --build build/release -j 8 && ctest --test-dir build/release --output-on-failure
   ```

---

## Sub-Task 9.3: Correlated Subqueries & `AUTO_INCREMENT` / `SERIAL`

### Why
Real-world schemas expect auto-generated surrogate primary keys (`SERIAL` / `AUTO_INCREMENT`) and correlated `EXISTS` / scalar subqueries (`WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id)`).

### Step 9.3.1 — Correlated Subqueries (`OuterRowContext`)
- **Files:** `include/tinydb/query/executor.hpp`, `src/query/executor.cpp`
- **Exact Requirements:**
  - Define `struct OuterRowContext { const TableInfo* schema{nullptr}; const Tuple* tuple{nullptr}; const OuterRowContext* parent{nullptr}; };`.
  - Pass optional `const OuterRowContext* outer_ctx = nullptr` into `evaluate_expr()`, `ExecutionContext`, `SubqueryEvaluator`, and `exec_select_with_ctes()`.
  - When `ColumnRefExpr` fails to resolve in the inner query's `schema`, walk `outer_ctx` outward to resolve outer table aliases / columns!
  - Support correlated `EXISTS` / `NOT EXISTS`, correlated `IN` / `NOT IN`, and correlated scalar subqueries in `WHERE` and `SELECT` lists.
  - Ensure `try_execute_vectorized()` skips queries containing subqueries.

### Step 9.3.2 — `AUTO_INCREMENT` / `SERIAL` Columns
- **Files:** `include/tinydb/query/lexer.hpp`, `src/query/lexer.cpp`, `include/tinydb/query/ast.hpp`, `src/query/parser.cpp`, `include/tinydb/query/catalog.hpp`, `src/query/catalog.cpp`, `src/query/executor.cpp`, `src/database.cpp`
- **Exact Requirements:**
  - Support `AUTO_INCREMENT` column constraint on `INT` / `BIGINT` columns and `SERIAL` type shorthand (`INT NOT NULL AUTO_INCREMENT`).
  - Add `bool auto_increment{false};` to `ColumnDef` and `int64_t next_auto_inc_id{1};` to `TableInfo` (persisted inside the `TDB4` catalog metadata tail, preserved across reopen and `VACUUM FULL`).
  - On `INSERT`:
    - When an `AUTO_INCREMENT` column is omitted or explicitly `NULL`, atomically allocate `next_auto_inc_id++` under `table->heap_mutex` and persist the updated counter.
    - When an explicit integer value `v >= next_auto_inc_id` is inserted, advance `next_auto_inc_id = v + 1` so future auto-generated IDs never collide.
  - Verify `INSERT ... RETURNING *` and JDBC `RETURN_GENERATED_KEYS` / `getGeneratedKeys()` automatically return the generated IDs.

### Gate 9.3 (MANDATORY before 9.4)
1. Add integration test `Phase9CorrelatedSubqueriesAndAutoIncrement` in `tests/integration/sql_integration_test.cpp` verifying correlated `EXISTS`/`NOT EXISTS`, correlated scalar subquery, nested correlation, `SERIAL` & `AUTO_INCREMENT` omitted/explicit/reopen/`VACUUM FULL` behavior, and `RETURNING id`.
2. Add JDBC test verifying `Statement.RETURN_GENERATED_KEYS` with `AUTO_INCREMENT`.
3. Run:
   ```bash
   cmake --build build/release -j 8
   ctest --test-dir build/release --output-on-failure
   mvn -B -f tinydb-net/pom.xml test
   ```

---

## Sub-Task 9.4: `NUMERIC(p, s)` Decimal, `UUID`, `TRIGGER`s & Full-Text Search (`FTS`)

### Why
Financial apps require exact decimal arithmetic (`NUMERIC`), distributed apps rely on `UUID`s, business rules often use `TRIGGER`s, and search-driven apps need built-in `FULLTEXT` indexing.

### Step 9.4.1 — `NUMERIC(p, s)` (Tag 9) & `UUID` (Tag 10) Across Full Stack (`TINYDB_ABI_VERSION = 5`)
- **Files:** `include/tinydb/common/types.hpp`, `src/common/types.cpp`, `src/common/serializer.cpp`, `include/tinydb/query/lexer.hpp`, `src/query/lexer.cpp`, `src/query/parser.cpp`, `src/query/executor.cpp`, `include/tinydb/c_api.h`, `src/c_api.cpp`, `tinydb-net/` (FFM, protocol, server, JDBC), `tdb-net/src/lib/` (`types.ts`, `tinydb-wire.ts`).
- **Exact Requirements:**
  - **`DataType::NUMERIC = 9`:** `struct NumericValue { int64_t hi{0}; uint64_t lo{0}; uint8_t scale{0}; };` (128-bit two's-complement scaled integer, up to 38 decimal digits, zero floating-point drift). Support `+`, `-`, `*`, `/`, comparisons, `SUM`/`AVG`/`MIN`/`MAX`, `CAST(... AS NUMERIC(p, s))`, binary serialization (`17` bytes payload), and `BPlusTree` slotted indexing.
  - **`DataType::UUID = 10`:** `struct UuidValue { std::array<uint8_t, 16> bytes{}; };` with RFC 4122 canonical string parsing/formatting (`xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`), `GEN_RANDOM_UUID()` (v4 CSPRNG using OS entropy), binary serialization (`16` bytes), and `BPlusTree` indexing.
  - Bump `TINYDB_ABI_VERSION` to `5u` in `include/tinydb/c_api.h` and `NativeBindings.EXPECTED_ABI_VERSION = 5` in Java while preserving `sizeof(tinydb_cell_t) == 40` and `sizeof(tinydb_result_t) == 72`.
  - Wire `NUMERIC` (`getBigDecimal` / `setBigDecimal`) and `UUID` across Java FFM, wire protocol, PG wire (`PgTypeOid`), JDBC, and Next.js studio.

### Step 9.4.2 — Row-Level `TRIGGER`s (`BEFORE` / `AFTER`)
- **Files:** `include/tinydb/query/lexer.hpp`, `ast.hpp`, `parser.cpp`, `catalog.hpp`, `catalog.cpp`, `executor.cpp`, `database.cpp`, `auth.cpp`
- **Exact Requirements:**
  - Parse `CREATE TRIGGER <name> BEFORE|AFTER INSERT|UPDATE|DELETE ON <table> FOR EACH ROW BEGIN <stmt>; [...] END;` and `DROP TRIGGER [IF EXISTS] <name>;`.
  - Persist `TriggerInfo` definitions in `Catalog` (`TDB4` metadata tail) and preserve across `VACUUM FULL`.
  - Execute matching triggers inside the same active transaction (so trigger failure rolls back the triggering DML statement cleanly!), exposing `NEW.<col>` (on `INSERT`/`UPDATE`) and `OLD.<col>` (on `UPDATE`/`DELETE`) with a recursion depth guard (`max_depth = 8`).

### Step 9.4.3 — Full-Text Search (`CREATE FULLTEXT INDEX` & `MATCH(col, 'query')`)
- **Files:** `include/tinydb/index/fts_index.hpp`, `src/index/fts_index.cpp` (register in `CMakeLists.txt`), `include/tinydb/query/ast.hpp`, `src/query/parser.cpp`, `include/tinydb/query/catalog.hpp`, `src/query/catalog.cpp`, `src/query/executor.cpp`
- **Exact Requirements:**
  - Parse `CREATE FULLTEXT INDEX <name> ON <table> (<col>);` and persist `IndexInfo::is_fulltext{false}` in `TDB4` catalog metadata.
  - Tokenize text (ASCII lowercase alphanumeric tokens, stopword-optional) into an inverted index stored in a backing B+Tree (`(token, RID)` entries) updated automatically on `INSERT`/`UPDATE`/`DELETE` and reclaimed on `DROP INDEX`/`DROP TABLE`.
  - Implement `MATCH(col, 'search terms')` returning a BM25 relevance score (`double`, `> 0.0` when matched, `0.0` otherwise) usable in both `WHERE MATCH(body, 'acid mvcc') > 0` and `ORDER BY MATCH(body, 'acid mvcc') DESC`.

### Gate 9.4 (Final Phase 9 Verification)
1. Add integration tests in `tests/integration/sql_integration_test.cpp`:
   - `Phase9NumericDecimalExactArithmeticAndUuidRoundTrip`
   - `Phase9TriggersBeforeAfterInsertUpdateDeleteAndRollback`
   - `Phase9FullTextSearchIndexAndBm25Ranking`
2. Run full cross-stack verification:
   ```bash
   cmake --build build/release -j 8
   ctest --test-dir build/release --output-on-failure
   ./build/release/tinydb_bench
   mvn -B -f tinydb-net/pom.xml clean test
   ./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit
   ```

---

## Phase 9 Progress & Verification Table (Agent MUST Fill After Each Sub-Task)

| Sub-Task | Scope | C++ Tests | Java Maven Tests | Next.js `tsc` | Status |
| :--- | :--- | :---: | :---: | :---: | :--- |
| **Baseline (Post-Phase 8)** | Commit `c7bc71c`, ABI v4 | 92/92 | 33/33 | 0 errors | Done |
| **9.1 Set Ops & Views** | `UNION`/`INTERSECT`/`EXCEPT`, `CREATE/DROP VIEW`, `TDB4` | 94/94 | 33/33 | _unchanged_ | Done |
| **9.2 Window Functions** | `OVER (PARTITION BY ... ORDER BY ...)`, `ROW_NUMBER`/`RANK`/`LAG`/`LEAD`/running aggs | 95/95 | 33/33 | _unchanged_ | Done |
| **9.3 Correlated Subqueries & `AUTO_INCREMENT`** | `OuterRowContext`, `SERIAL`/`AUTO_INCREMENT`, JDBC `getGeneratedKeys` | 96/96 | 33/33 | _unchanged_ | Done |
| **9.4 `NUMERIC`, `UUID`, `TRIGGER`, `FTS`** | ABI v5, 128-bit `NUMERIC`, RFC 4122 `UUID`, `TRIGGER`s, BM25 `FULLTEXT` | 99/99 | 33/33 | 0 errors | Done |

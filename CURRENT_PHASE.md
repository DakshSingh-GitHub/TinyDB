# TDB — Current Execution Specification: Phase 10 (Security Parity, Engine RBAC, FTS5-Lite, Durability Benchmarks, Fuzzing, Hot Backup & Docs Refresh)

> **Strict Agent Contract:** This document is the **authoritative, step-by-step execution specification** for **Phase 10**, designed to close every remaining code-verified competitive gap in TDB:
> 1. **10.1 — Native `tdb serve` Security Parity:** Add `AUTH` + `DB_USER_*` opcodes, fail-closed `--require-auth` (auto-enabled on non-loopback binds), and optional compile-time TLS 1.3 (`-DTDB_ENABLE_TLS=ON`) in `src/server/wire_server.cpp`.
> 2. **10.2 — Engine-Enforced PAT RBAC & `allowedTables`:** Push PAT role + `allowedTables` into the C++23 engine (`Session::set_principal`) via C ABI + wire opcode `0x14`, closing the gap where `allowedTables` was metadata-only and eliminating regex-only SQL filtering.
> 3. **10.3 — Full-Text Search Upgrade (FTS5-Lite):** Add Porter-lite stemming, English stop words, prefix (`term*`), exact phrase (`"a b"`), `-term` negation, and real corpus `total_docs` / `doc_frequency` BM25 scoring (replacing the hardcoded `4` in `src/query/executor.cpp`).
> 4. **10.4 — Durability Benchmarks (`sync_on_commit = true`) & Deterministic Fuzz/Crash Suite:** Extend `benchmarks/bench_main.cpp` with fsync single-thread, 8-thread group-commit, and AES-256-GCM benchmarks; add deterministic SQL property fuzzing + torn-WAL crash fault-injection tests.
> 5. **10.5 — Online Hot Backup (`BACKUP TO`) & Experimental WASM Target:** Add `BACKUP TO '<path>';`, `Database::backup_to()`, `tdb backup` CLI, and an `__EMSCRIPTEN__` / `-DTDB_BUILD_WASM=ON` build path for `tdb_core`.
> 6. **10.6 — Documentation Refresh:** Update `USP.md`, `CONTEXT.md`, `upcoming/ROADMAP_TO_10.md`, and `docs/tdb.1` with Phase 9.5, `tdb-client 1.1.0`, and Phase 10 features + measured durability benchmarks.
>
> **Mandatory Execution Rules (Read Carefully Before Editing Anything):**
> 1. **Execute strictly in order:** `10.1 → 10.2 → 10.3 → 10.4 → 10.5 → 10.6`. Do **not** skip ahead or start the next sub-task until the current sub-task's Verification Gate passes 100%.
> 2. **Zero warnings & zero regressions:**
>    - C++23 (`cmake --build build/release -j 8 && ctest --test-dir build/release --output-on-failure`) must compile cleanly under `-Wall -Wextra -Wpedantic -Wconversion -Wshadow` and pass 100% of tests.
>    - Java 25 (`mvn -B -f tdb-java/pom.xml test`) must pass 100% of tests.
>    - Next.js 15 (`./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit`) must exit `0` with **0 errors**.
>    - Python (`PYTHONPATH=sdk/python/tdb-client/src python3 -m unittest discover -s sdk/python/tdb-client/tests -v`) must pass 100% of tests.
> 3. **Preserve ABI & File Format Compatibility:**
>    - Keep `TDB_ABI_VERSION = 5u` in `include/tdb/c_api.h` and **do not modify** `tdb_cell_t` (40 B) or `tdb_result_t` (72 B) layouts or existing exported function signatures. New C ABI functions must be strictly additive.
>    - Do **not** break existing `.db` / `.wal` formats (`TDB1` v1/v2, `TDB3`/`TDB4`, `TDBE`/`TWE1`).
> 4. **Preserve Zero-Dependency Default C++ Build:**
>    - Default CMake build (`-DTDB_ENABLE_TLS=OFF`, `-DTDB_BUILD_WASM=OFF`) must require **zero** external C++ libraries beyond the C++23 standard library and OS sockets/syscalls.
> 5. **No UI version tags:** Do **not** add `v1.0`, `ABI v5`, or version badges to `tdb-net` UI components.
> 6. **Update the Progress Table** at the bottom of this file after each sub-task gate passes.

---

## Baseline Reference (Current Codebase)

- **C++23 Core:** `include/tdb/`, `src/`, `main.cpp`, `CMakeLists.txt` (targets: `tdb_core`, `tdb_shared` → `libtdb`, `tdb`, `tdb_bench`, `tdb_unit_tests`, `tdb_integration_tests`, `tdb_recovery_tests`).
- **Java 25 Layer:** `tdb-java/` (`tdb-native`, `tdb-protocol`, `tdb-server`, `tdb-jdbc`).
- **Web Studio & HTTPS API:** `tdb-net/` (Next.js 15, `src/lib/pat-auth.ts`, `src/lib/v1-session.ts`, `src/app/api/v1/*`).
- **Python SDK:** `sdk/python/tdb-client/` (`tdb-client 1.1.0`, PEP 249, local `.db` via C ABI v5 + remote HTTPS).
- **Existing Wire OpCodes (`OpCode.java` & `tdb-wire.ts`):**
  - Requests used: `0x01` (`PING`) through `0x13` (`CLOSE_CURSOR`). Next free request opcode: **`0x14`**.
  - Responses used: `0x81` (`PONG`) through `0x8D` (`CURSOR_CLOSED`), `0xFF` (`ERROR`). Next free response opcode: **`0x8E`**.

---

# SUB-TASK 10.1: Native `tdb serve` Security Parity (`AUTH`, `DB_USER_*`, Fail-Closed Mode & Optional TLS 1.3)

### Problem
`src/server/wire_server.cpp` currently handles only `PING`, `QUERY`, `CHECKPOINT`, `CLOSE`, `SCHEMA_INFO`, `PREPARE_STMT`, `EXEC_PREPARED`, `CLOSE_STMT`, `QUERY_STREAM`, `FETCH_BATCH`, and `CLOSE_CURSOR` over plaintext TCP with every connection running as `UserRole::System`. It has no `AUTH`, no `DB_USER_*` management, no fail-closed auth requirement for non-loopback binds, and no TLS 1.3 option.

### Step 10.1a — Extend `WireServerConfig` (`include/tdb/server/wire_server.hpp`)
Add the following fields to `tdb::server::WireServerConfig`:
```cpp
bool require_auth{false};
bool allow_insecure_no_auth{false};
bool require_tls{false};
std::string tls_cert_path{};
std::string tls_key_path{};
```
Add a helper function declaration:
```cpp
[[nodiscard]] bool is_loopback_host(std::string_view host) noexcept;
```
(`is_loopback_host` returns `true` only for `"127.0.0.1"`, `"::1"`, or `"localhost"`.)

### Step 10.1b — Wire Protocol `AUTH` & `DB_USER_*` Support (`src/server/wire_server.cpp`)
1. Add opcode constants matching `tdb-java/tdb-protocol/src/main/java/io/tdb/protocol/OpCode.java`:
   - Requests: `kOpAuth = 0x05`, `kOpDbUserUpsert = 0x0A`, `kOpDbUserSwitch = 0x0B`, `kOpDbUserList = 0x0C`
   - Responses: `kRespAuthOk = 0x84`, `kRespDbUsersResponse = 0x88`
2. Inspect `tdb-java/tdb-protocol/src/main/java/io/tdb/protocol/ProtocolCodec.java` before coding to ensure **byte-for-byte identical** payload encoding/decoding for:
   - `AUTH` (`[string username][string password]`) → `AUTH_OK` (`[string role]`)
   - `DB_USER_UPSERT` (`[string username][string password][string role][string allowedTablesCsv]`) → `UPDATE_OK`
   - `DB_USER_SWITCH` (`[string username][string password]`) → `AUTH_OK` (`[string role]`)
   - `DB_USER_LIST` (empty payload) → `DB_USERS_RESPONSE` (`[string jsonArray]`)
3. Authentication rules in `WireServer::handle_client()`:
   - Track `bool authenticated = !effective_require_auth;` per connection.
   - `effective_require_auth` is `true` if `config_.require_auth` is `true` OR `(!is_loopback_host(config_.host) && !config_.allow_insecure_no_auth)`.
   - When `!authenticated`, reject any opcode other than `kOpPing`, `kOpAuth`, and `kOpClose` with `kRespError` (`ErrorCode::PermissionDenied`, `"Authentication required"`).
   - On `kOpAuth`:
     1. First try `auth::authenticate_parent_user(username, password)`. If matched, call `session->set_principal(*parent_principal)` and reply `kRespAuthOk` with `auth::role_to_string(parent_principal->role)`.
     2. Otherwise try `session->authenticate(username, password)` (checks `__tinydb_users` inside the `.db` file). If ok, reply `kRespAuthOk` with `auth::role_to_string(session->principal_copy().role)`.
     3. Otherwise reply `kRespError` (`ErrorCode::PermissionDenied`, `"Invalid credentials"`). Do **not** close the connection so clients can retry.
   - On `kOpDbUserSwitch`: call `session->authenticate(username, password)` and return `kRespAuthOk`.
   - On `kOpDbUserUpsert`: call `db_->upsert_user(session->principal_copy(), username, password, role, allowed_tables)` and return `kRespUpdateOk`.
   - On `kOpDbUserList`: call `db_->list_users(session->principal_copy())`, serialize as `[{"username":"...","role":"...","allowedTables":["..."]}]` (reusing the same JSON escaping style as `src/c_api.cpp`), and return `kRespDbUsersResponse`.

### Step 10.1c — Optional Compile-Time TLS 1.3 (`CMakeLists.txt` & `src/server/wire_server.cpp`)
1. In `CMakeLists.txt`:
   - Add `option(TDB_ENABLE_TLS "Enable OpenSSL TLS 1.3 support in native tdb serve" OFF)`.
   - When `TDB_ENABLE_TLS` is `ON`:
     ```cmake
     find_package(OpenSSL REQUIRED)
     target_link_libraries(tdb_core PUBLIC OpenSSL::SSL OpenSSL::Crypto)
     target_compile_definitions(tdb_core PUBLIC TDB_WITH_OPENSSL=1)
     ```
   - Keep `OFF` as the default so zero-dependency builds remain unchanged.
2. In `src/server/wire_server.cpp`:
   - Introduce a small internal `ClientTransport` struct wrapping `int fd` (and `SSL* ssl{nullptr}` when `#ifdef TDB_WITH_OPENSSL`) with `read_exact(uint8_t*, size_t)` and `write_exact(const uint8_t*, size_t)`.
   - In `WireServer::start()`:
     - If `config_.require_tls || !config_.tls_cert_path.empty() || !config_.tls_key_path.empty()`:
       - Under `#ifndef TDB_WITH_OPENSSL`: fail closed immediately with `ErrorCode::InvalidArgument` (`"TLS requested but tdb was built without -DTDB_ENABLE_TLS=ON"`).
       - Under `#ifdef TDB_WITH_OPENSSL`: require both `tls_cert_path` and `tls_key_path`, create `SSL_CTX_new(TLS_server_method())`, call `SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION)`, load cert chain (`SSL_CTX_use_certificate_chain_file`) and private key (`SSL_CTX_use_PrivateKey_file`), verify `SSL_CTX_check_private_key`, and wrap each accepted `client_fd` with `SSL_new` + `SSL_accept`. Clean up `SSL*` on disconnect and `SSL_CTX*` in `WireServer::stop()`.

### Step 10.1d — CLI Flags in `main.cpp`
In the `tdb serve` argument parser in `main.cpp`:
- Add `--require-auth`, `--allow-insecure-no-auth`, `--tls-cert <pem>`, `--tls-key <pem>`, `--require-tls`.
- Also respect env var `TDB_REQUIRE_AUTH=1` / `true`.
- Print startup banner clearly showing `auth=required|disabled` and `tls=TLSv1.3|plaintext`.
- Update `tdb serve --help` output.

### Gate 10.1 (MANDATORY before 10.2)
1. Add tests in `tests/integration/sql_integration_test.cpp`:
   - `Phase10NativeWireServerEnforcesAuthAndDbUserRbac`: starts `WireServer` with `require_auth = true`, verifies unauthenticated `QUERY` fails with `PermissionDenied`, authenticates as a DB `viewer` user (with `allowed_tables = {"public_tbl"}`), verifies `SELECT` on `public_tbl` succeeds, `SELECT` on `secret_tbl` fails, and `INSERT` fails.
   - `Phase10NativeWireServerFailClosedNonLoopbackAndTlsWithoutOpenSSL`: verifies `is_loopback_host()` logic and that requesting `require_tls = true` without OpenSSL returns an error cleanly.
2. Run:
   ```bash
   cmake --build build/release -j 8
   ctest --test-dir build/release --output-on-failure
   ```

---

# SUB-TASK 10.2: Engine-Enforced PAT RBAC & `allowedTables` Enforcement

### Problem
In `tdb-net/src/lib/pat-auth.ts`, `PatRecord.allowedTables` is saved and returned in JSON, but **never enforced**. In `tdb-net/src/lib/v1-session.ts`, `allocateV1Session()` opens a session on `TdbServer` without setting a restricted C++ `AuthPrincipal`, leaving authorization to regex/keyword checks in `isSqlAllowedForRole()`.

### Step 10.2a — Additive C ABI Helper (`include/tdb/c_api.h`, `src/c_api.cpp`)
1. Append to `include/tdb/c_api.h` (do **not** change `TDB_ABI_VERSION` or any existing struct):
   ```c
   /*
    * Sets session's active principal to an arbitrary role ("admin", "editor", "viewer")
    * with an optional comma-separated table allowlist (NULL or empty = all tables).
    * Enforced directly by the C++ AST authorizer on all subsequent queries and prepared statements.
    */
   TDB_API int32_t tdb_session_set_scoped_principal(tdb_session_t* session,
                                                    const char* username,
                                                    const char* role,
                                                    const char* allowed_tables_csv,
                                                    char** out_err);
   ```
2. Implement in `src/c_api.cpp`:
   - Validate `session`, `username`, `role` via `tdb::auth::parse_user_role(role)`.
   - Reject `UserRole::System` / `UserRole::ParentSuperuser` via this function (only `"admin"`, `"editor"`, `"viewer"` allowed).
   - Parse `allowed_tables_csv` with `tdb::auth::parse_allowed_tables(...)` into `AuthPrincipal::allowed_tables` (lowercased via `tdb::auth::to_lower_ascii`).
   - Construct `AuthPrincipal` with `is_parent = false` and call `session->session->set_principal(std::move(principal))`.
3. Double-check `src/common/auth.cpp` (`authorize_statement` and `authorize_explain`):
   - Verify that **every** table referenced in a query (including `FROM`, `JOIN`, subqueries, `WITH` CTE bodies, `INSERT`/`UPDATE`/`DELETE` targets, and `VIEW` underlying tables) is checked against `principal.can_access_table(table_name)`.
   - If `WITH` CTEs or subqueries or `UNION` branches are missing recursive table extraction in `auth.cpp`, add a recursive AST table-collector helper so no subquery/CTE can bypass `allowed_tables`!

### Step 10.2b — Wire Protocol Opcode `0x14` + Java FFM & Server (`tdb-java/`)
1. **`tdb-java/tdb-native/`**:
   - In `NativeBindings.java`: add optional downcall `sessionSetScopedPrincipalHandle` for `tdb_session_set_scoped_principal` (`(ADDRESS, ADDRESS, ADDRESS, ADDRESS, ADDRESS) -> JAVA_INT`).
   - In `TdbSession.java`: add `public void setScopedPrincipal(String username, String role, String allowedTablesCsv)`.
2. **`tdb-java/tdb-protocol/`**:
   - In `OpCode.java`: add `public static final byte SESSION_SET_SCOPE = 0x14;` and `public static final byte SCOPE_SET = (byte) 0x8E;`.
   - In `ProtocolMessage.java`: add `record SessionSetScopeRequest(String username, String role, String allowedTablesCsv)` and `record ScopeSetResponse(String username, String role)`.
   - In `ProtocolCodec.java`: encode/decode `0x14` (`[string username][string role][string allowedTablesCsv]`) and `0x8E` (`[string username][string role]`).
3. **`tdb-java/tdb-server/src/main/java/io/tdb/server/TdbServer.java`**:
   - Handle `OpCode.SESSION_SET_SCOPE`: require the connection to have an open `TdbSession` (and if `requireAuth` is enabled, require the connection to be authenticated as a privileged/parent user before delegating scope). Call `session.setScopedPrincipal(req.username(), req.role(), req.allowedTablesCsv())` and reply `ScopeSetResponse`.

### Step 10.2c — Wire PAT Scope into `tdb-net` (`tdb-net/src/`)
1. **`tdb-net/src/lib/tdb-wire.ts`**:
   - Add `SESSION_SET_SCOPE = 0x14` and `SCOPE_SET = 0x8E` to `OpCode`.
   - Add `buildSessionSetScopeFrame(username: string, role: string, allowedTablesCsv: string): Buffer` and decode `SCOPE_SET` in `decodeResponseFrame()`.
2. **`tdb-net/src/lib/v1-session.ts`**:
   - In `allocateV1Session()`, immediately after `OPEN_DB` succeeds, send `buildSessionSetScopeFrame(\`pat:${pat.id}\`, pat.role, (pat.allowedTables ?? []).join(","))` and throw if response is `ERROR` or not `SCOPE_SET`.
   - Store `patId` and `allowedTables` on `PooledSession` (or validate `existing.user === \`pat:${pat.id}\`` in `getOrOpenV1Session()` so a session created by one PAT can **never** be reused by a different PAT with different permissions!).
3. **`tdb-net/src/app/api/v1/query/route.ts`**:
   - Keep `isSqlAllowedForRole(pat.role, sql)` as a fast-fail pre-check, **and** rely on the C++ engine's AST RBAC enforcement on `session` for full table-allowlist and subquery/CTE/prepared-statement enforcement.
   - Map `TDB_ERR_PERMISSION_DENIED` (`12`) responses from the engine to HTTP `403` (instead of `400`).
4. **`tdb-net/src/app/settings/tokens/page.tsx`**:
   - Ensure the token creation form includes an optional `"Allowed Tables (comma-separated, blank = all)"` input when role is `viewer` or `editor`, sends `allowedTables: string[]` to `POST /api/tokens`, and displays `allowedTables` in the active tokens table.

### Gate 10.2 (MANDATORY before 10.3)
1. C++ test in `tests/integration/auth_integration_test.cpp`: verify `tdb_session_set_scoped_principal` blocks `SELECT` on disallowed tables (including via `JOIN`, subquery, CTE, and `UNION`) and blocks writes for `viewer`.
2. Java test in `tdb-java/tdb-server/src/test/java/io/tdb/server/TdbServerTest.java`: verify `SESSION_SET_SCOPE` enforces role and `allowedTables` over TCP.
3. Run:
   ```bash
   cmake --build build/release -j 8 && ctest --test-dir build/release --output-on-failure
   mvn -B -f tdb-java/pom.xml test
   ./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit
   ```

---

# SUB-TASK 10.3: Full-Text Search Upgrade (FTS5-Lite)

### Problem
`src/index/fts_index.cpp` (130 LOC) only splits lowercase ASCII alphanumeric tokens with no stemming, no stop words, no prefix matching, no phrase queries, and no negation. Worse, `src/query/executor.cpp:1739-1752` hardcodes `total_docs = 4` and `df_map[t] = 1` when evaluating `MATCH(col, query)`.

### Step 10.3a — Upgrade Tokenizer, Stemmer & Query Parser (`include/tdb/index/fts_index.hpp`, `src/index/fts_index.cpp`)
1. Add a lightweight, zero-dependency, deterministic **English stop-word set** (~50 common words: `"a"`, `"an"`, `"the"`, `"and"`, `"or"`, `"of"`, `"to"`, `"in"`, `"on"`, `"at"`, `"for"`, `"with"`, `"by"`, `"is"`, `"are"`, `"was"`, `"were"`, `"be"`, `"been"`, `"this"`, `"that"`, `"it"`, `"as"`, `"from"`, `"not"`, etc.).
2. Add a deterministic **Porter-lite English stemmer** `FtsIndex::stem(std::string_view token)`:
   - Only stem tokens of length ≥ 4 so short identifiers/codes are never mangled.
   - Strip common English inflectional suffixes cleanly (e.g., `-ies` → `-y`, `-sses` → `-ss`, `-s` (not `-ss`/`-us`), `-ing` (preserving stem ≥ 3), `-ed` (preserving stem ≥ 3), `-ment`, `-tion` → `-t`, `-ness`, `-ly`).
   - Add `FtsIndex::analyze_tokens(std::string_view text)` returning stemmed, stop-word-filtered terms (fall back to un-filtered lowercase tokens if *all* tokens were stop words so queries like `"to be"` still work).
3. Add a structured query parser `FtsQuery`:
   ```cpp
   struct FtsQuery {
       std::vector<std::string> terms;         // stemmed positive terms
       std::vector<std::string> prefixes;      // lowercase prefix strings (from `term*`)
       std::vector<std::string> phrases;       // normalized space-joined phrases (from `"exact phrase"`)
       std::vector<std::string> excluded;      // stemmed excluded terms (from `-term` or `NOT term`)
   };
   [[nodiscard]] static FtsQuery parse_query(std::string_view query_text);
   ```
   - Double-quoted `"foo bar"` parses into `phrases` (and its component stemmed terms are also added to `terms` for candidate retrieval).
   - Trailing `*` (e.g., `transact*`, min length 2 before `*`) parses into `prefixes`.
   - Leading `-word` or `NOT word` parses into `excluded`.
4. Add `FtsIndex::prefix_doc_frequency(BPlusTree& tree, std::string_view prefix)` using `BPlusTree::range_scan(Value{prefix}, Value{next_prefix}, true, false)` (where `next_prefix` increments the last byte of `prefix`).
5. Update `FtsIndex::index_document()` and `FtsIndex::remove_document()` to index `unique_terms()` (now stemmed & stop-word filtered).
6. Update `FtsIndex::compute_bm25()`:
   - Parse `query_text` via `parse_query()`.
   - Return `0.0` immediately if any `excluded` term appears in the document's analyzed tokens.
   - Return `0.0` immediately if any `phrases` entry does not appear as a contiguous case-insensitive token sequence in `doc_text`.
   - Score all matching `terms` and `prefixes` using standard BM25 (`k1 = 1.2`, `b = 0.75`, positive Lucene IDF `std::log(1.0 + (n_docs - df + 0.5) / (df + 0.5))`).

### Step 10.3b — Fix Hardcoded `total_docs = 4` & `df_map` in `MATCH()` (`src/query/executor.cpp`)
1. Inspect `src/query/executor.cpp` around lines `1735–1760` where `MATCH(col, query)` is evaluated.
2. Replace the hardcoded `total_docs = 4` and `df_map[t] = 1`:
   - Pass/resolve the table's real `total_docs` from `StatsCatalog` (if `ANALYZE` has run) or a lightweight cached table row count (fallback `std::max<std::size_t>(1, row_count)`).
   - When the column argument is a `ColumnRefExpr` belonging to a table with a `FULLTEXT` index (`IndexInfo::is_fulltext`), open that `BPlusTree` once per query execution (cache `df_map` per query on `EvalContext` / executor state, **not** re-scanning the B+Tree on every row!) and compute real `doc_frequency(tree, term)` and `prefix_doc_frequency(tree, prefix)`.
   - Keep existing `SELECT ... WHERE MATCH(body, '...') > 0 ORDER BY MATCH(body, '...') DESC` syntax 100% compatible.

### Gate 10.3 (MANDATORY before 10.4)
1. Add unit tests in `tests/unit/bplus_tree_test.cpp` (or new `tests/unit/fts_test.cpp` registered in `tests/CMakeLists.txt`) testing:
   - Stemming (`"running"` matches `"runs"` / `"run"`), stop words (`"the"` ignored), prefix (`"datab*"` matches `"database"` and `"databases"`), exact phrase (`"acid transactions"` matches `"ACID transactions"` and rejects `"transactions are ACID"`), negation (`"database -nosql"` excludes rows containing `"nosql"`).
2. Add integration test `Phase10FtsStemmingPhrasePrefixNegationAndRealBm25` in `tests/integration/sql_integration_test.cpp` verifying that rarer terms receive strictly higher BM25 scores than common terms across a 20+ row corpus.
3. Run:
   ```bash
   cmake --build build/release -j 8 && ctest --test-dir build/release --output-on-failure
   ```

---

# SUB-TASK 10.4: Durability Benchmarks (`sync_on_commit = true`) & Deterministic Fuzz/Crash Suite

### Problem
`benchmarks/bench_main.cpp` only runs with `sync_on_commit = false`, leaving no published durability-on numbers (`fsync` / group commit / AES-256-GCM). And tests lack a deterministic SQL property fuzzer and torn-WAL crash fault-injection suite.

### Step 10.4a — Upgrade `benchmarks/bench_main.cpp`
1. Add CLI flag parsing to `int main(int argc, char** argv)`:
   - `--fast` (default, existing `sync_on_commit = false` suite — preserves fast CI/local runs)
   - `--durable` (runs the new `sync_on_commit = true` + encryption benchmarks)
   - `--all` (runs both `--fast` and `--durable`)
   - `--json <path>` (optional: writes machine-readable JSON array of `{name, ops, total_ms, ops_per_sec, p50_us, p99_us}`)
2. Implement the `--durable` benchmark suite (separate temp `.db` per workload, cleaned up on exit):
   - **Durable Single-Thread Commits (`sync=true`, 500 single-row txns)**
   - **Durable Batched Inserts (`sync=true`, 10k rows in 100-row txns)**
   - **Durable Group Commit (8 writer threads, 200 txns/thread, `sync=true`, `group_commit_linger_us = 0`)**
   - **Durable Group Commit w/ Linger (8 writer threads, 200 txns/thread, `sync=true`, `group_commit_linger_us = 500`)**
   - **AES-256-GCM Encrypted Inserts (10k batched, `sync=false`) & PK Lookups (5k)**
   - **AES-256-GCM Encrypted Durable Commits (500 txns, `sync=true`)**

### Step 10.4b — Deterministic SQL Property Fuzzer & Torn-WAL Crash Injector (`tests/recovery/fuzz_crash_test.cpp`)
1. Create `tests/recovery/fuzz_crash_test.cpp` and add it to `tdb_recovery_tests` in `tests/CMakeLists.txt`.
2. **Test 1: `DeterministicSqlFuzzModelCheck`** (fixed seed `0x54444231ULL`, ~500 randomized ops, runs in <3s in Release):
   - Creates a table `fuzz_t (id INT PRIMARY KEY, val INT, tag VARCHAR(64))` + secondary index on `val`.
   - Maintains a ground-truth `std::map<int64_t, std::pair<int64_t, std::string>>` in memory.
   - Randomly executes `INSERT`, `UPDATE`, `DELETE`, `BEGIN` + multi-op + `COMMIT`, `BEGIN` + multi-op + `ROLLBACK`, `BEGIN` + `SAVEPOINT sp1` + ops + `ROLLBACK TO sp1` + `COMMIT`, `SELECT` with `WHERE`/`ORDER BY`/`LIMIT`, and periodic `VACUUM`.
   - After every committed/rolled-back step (or every 10 steps), asserts full `SELECT id, val, tag FROM fuzz_t ORDER BY id ASC;` matches the ground-truth map **row-for-row**.
3. **Test 2: `TornWalCrashRecoveryUnencryptedAndEncrypted`**:
   - Parameterized (or loop) over both **plain** (`encryption_key = ""`) and **AES-256-GCM encrypted** (`encryption_key = "fuzz-secret-key"`).
   - Performs 30 committed transactions + 1 uncommitted transaction, copies the `.db` and `.db.wal` files **without** clean close (simulating power loss by keeping WAL intact), then creates torn-tail copies of `.db.wal` truncated at 10 deterministic offsets (including mid-record and mid-`TWE1` frame).
   - Reopens each copy with `Database::open()` and asserts:
     - Open succeeds (no crash, no unhandled error).
     - No uncommitted rows are visible.
     - All rows committed *before* the truncation point remain intact and readable, and `SELECT COUNT(*)` / PK index lookups agree with `SeqScan`.

### Gate 10.4 (MANDATORY before 10.5)
1. Run:
   ```bash
   cmake --build build/release -j 8
   ctest --test-dir build/release --output-on-failure
   ./build/release/tdb_bench --all
   ```
2. Record the exact measured `--all` benchmark table (you will paste it into `USP.md` in Sub-Task 10.6).

---

# SUB-TASK 10.5: Online Hot Backup (`BACKUP TO`) & Experimental WASM Target

### Problem
TDB is single-node with no online backup primitive (copying a `.db` file while writers are active risks a torn copy without checkpointing/locking), and has no WASM build path.

### Step 10.5a — `Database::backup_to()` & `BACKUP TO '<path>';` SQL Statement
1. **Engine (`include/tdb/database.hpp`, `src/database.cpp`):**
   - Add `[[nodiscard]] Result<void> backup_to(const std::filesystem::path& dest_path);` on `Database`.
   - Implementation:
     1. Reject if `dest_path` resolves to the same file as `db_path_` (`ErrorCode::InvalidArgument`).
     2. Acquire `std::unique_lock<std::shared_mutex> lock(schema_latch_)` (brief exclusive quiesce — no active DML/DDL mutation during copy).
     3. Flush all dirty pages and checkpoint WAL (`buffer_pool_->flush_all()`, `wal_manager_->flush()`, checkpoint).
     4. Copy `db_path_` to `dest_path.string() + ".tmp"` using standard C++ binary I/O (or `std::filesystem::copy_file` with `overwrite_existing`), `fsync` the temp file, and atomically `std::filesystem::rename(tmp, dest_path)`.
     5. Remove any stale `dest_path.string() + ".wal"` so the backup is a clean, standalone, single-file `.db` (preserving AES-256-GCM encryption if the source DB is encrypted!).
2. **SQL (`include/tdb/query/lexer.hpp`, `src/query/lexer.cpp`, `include/tdb/query/ast.hpp`, `src/query/parser.cpp`, `src/common/auth.cpp`, `src/database.cpp`):**
   - Add `KW_BACKUP` and `KW_TO` (check if `KW_TO` already exists for `RENAME TO` / `ROLLBACK TO` — reuse it!).
   - Add `struct BackupStmt { std::string dest_path; };` to `Statement` variant.
   - Parse `BACKUP TO '<path>' [;]` (strictly privileged: `principal.is_privileged()` required in `auth::authorize_statement`, rejected for `viewer`/`editor`).
   - Execute inside `Session::execute()`: reject if inside an active explicit transaction (`"BACKUP TO cannot run inside a transaction"`), otherwise call `db_->backup_to(stmt.dest_path)` and return `QueryResult` with message `"Backup written to <dest_path>"`.
3. **C ABI & CLI (`include/tdb/c_api.h`, `src/c_api.cpp`, `main.cpp`):**
   - Add additive `TDB_API int32_t tdb_backup_to(tdb_handle_t* handle, const char* dest_path, char** out_err);`.
   - Add CLI subcommand `tdb backup <source_db> <dest_db> [--encryption-key-env <VAR>]` in `main.cpp`.

### Step 10.5b — Experimental Emscripten / WASM Build Target (`CMakeLists.txt`, `src/storage/disk_manager.cpp`, `docs/wasm.md`)
1. In `CMakeLists.txt`:
   - Add `option(TDB_BUILD_WASM "Build tdb_core for WebAssembly (Emscripten)" OFF)`.
   - When `EMSCRIPTEN` or `TDB_BUILD_WASM` is enabled:
     - Exclude `src/server/wire_server.cpp` from `tdb_core` (browsers have no POSIX listening sockets).
     - Disable `tdb`, `tdb_shared`, `tdb_bench`, `tdb_quickstart` by default and add an optional `tdb_wasm` executable/module target exporting the C ABI (`tdb_open`, `tdb_session_open`, `tdb_session_exec`, `tdb_free_result`, `tdb_session_close`, `tdb_close`) with `-sEXPORTED_FUNCTIONS=... -sMODULARIZE=1 -sALLOW_MEMORY_GROWTH=1 -sFORCE_FILESYSTEM=1`.
2. In `src/storage/disk_manager.cpp`:
   - Guard `flock()` calls with `#if !defined(__EMSCRIPTEN__)` (MEMFS/IDBFS in Emscripten does not implement POSIX `flock`, so treat file locking as a no-op under `__EMSCRIPTEN__`).
   - Guard `mmap()` fast path with `#if !defined(__EMSCRIPTEN__)` so WASM uses standard `pread`/`pwrite`.
3. Create `docs/wasm.md` documenting the exact `emcmake cmake -DTDB_BUILD_WASM=ON` build steps, current limitations (in-memory MEMFS / IDBFS persistence, no `tdb serve`), and JS usage snippet.

### Gate 10.5 (MANDATORY before 10.6)
1. Add integration test `Phase10OnlineBackupToSingleFilePlainAndEncrypted` in `tests/integration/sql_integration_test.cpp`:
   - Runs `BACKUP TO '<dest>'` on an active database (both plain and AES-256-GCM encrypted), verifies `viewer`/`editor` are rejected with `PermissionDenied`, opens the backup `.db` independently (without any `.wal`), and verifies all committed rows match.
2. Run:
   ```bash
   cmake --build build/release -j 8 && ctest --test-dir build/release --output-on-failure
   mvn -B -f tdb-java/pom.xml test
   ./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit
   PYTHONPATH=sdk/python/tdb-client/src python3 -m unittest discover -s sdk/python/tdb-client/tests -v
   ```
   *(If `emcc` is installed on the host, also test `emcmake cmake -B build/wasm -DTDB_BUILD_WASM=ON && cmake --build build/wasm`; if not installed, verify native build cleanly compiles with the `#if !defined(__EMSCRIPTEN__)` guards.)*

---

# SUB-TASK 10.6: Documentation Refresh (`USP.md`, `CONTEXT.md`, `upcoming/ROADMAP_TO_10.md`, `docs/tdb.1`)

### Exact Requirements
1. **`USP.md`:**
   - Update `Last Updated` date and scope to **Post-Phase 10**.
   - Add **Phase 9.5** (PAT HTTPS `/api/v1/*` API, `tdb login`/`connect`/`proxy`, `PgCatalogEmulator`, `tdb-client 1.1.0` local + remote Python PEP 249 SDK) and **Phase 10** (native `tdb serve` auth + optional TLS 1.3, engine-enforced PAT `allowedTables`, FTS5-lite, durability benchmarks + fuzz/crash suite, `BACKUP TO`, experimental WASM build).
   - Add a **Measured Durability & Encryption Benchmarks (`sync_on_commit = true`)** table using the **exact** numbers captured in Gate 10.4 (do not invent or estimate numbers).
   - Keep Section 6 ("Honest Remaining Gaps") grounded and accurate (e.g., no distributed Raft/HA replication yet, multi-process concurrent *writes* still require a server, WASM is experimental MEMFS/IDBFS).
2. **`CONTEXT.md`:**
   - Append concise **Section 12 (Phase 9.5)** and **Section 13 (Phase 10)** entries with exact file paths, test counts, and benchmark numbers.
3. **`upcoming/ROADMAP_TO_10.md`:**
   - Update the top status header and check off all completed items across Phases 1–7 so it no longer claims "Current Rating: 7.5/10 — MVCC: None — Optimizer: None".
4. **`docs/tdb.1`:**
   - Document `tdb serve` new flags (`--require-auth`, `--allow-insecure-no-auth`, `--tls-cert`, `--tls-key`, `--require-tls`) and `tdb backup <src> <dst>`.

### Gate 10.6 (Final Phase 10 Sign-Off)
Run the full cross-stack verification suite and confirm 100% pass:
```bash
cmake --build build/release -j 8
ctest --test-dir build/release --output-on-failure
mvn -B -f tdb-java/pom.xml test
./tdb-net/node_modules/.bin/tsc -p tdb-net/tsconfig.json --noEmit
PYTHONPATH=sdk/python/tdb-client/src python3 -m unittest discover -s sdk/python/tdb-client/tests -v
```

---

## Phase 10 Progress & Verification Table (Agent MUST Fill After Each Sub-Task)

| Sub-Task | Scope | C++ Tests | Java Maven Tests | Next.js `tsc` | Python Tests | Status |
| :--- | :--- | :---: | :---: | :---: | :---: | :--- |
| **10.1 Native `tdb serve` Security** | `AUTH`, `DB_USER_*`, fail-closed non-loopback, optional OpenSSL TLS 1.3 | 102/102 | _unchanged_ | _unchanged_ | _unchanged_ | Done |
| **10.2 Engine-Enforced PAT RBAC** | `tdb_session_set_scoped_principal`, opcode `0x14`, `v1-session.ts` + `allowedTables` | 103/103 | 35/35 | 0 errors | _unchanged_ | Done |
| **10.3 FTS5-Lite Upgrade** | Stemming, stop words, `prefix*`, `"phrase"`, `-negation`, real BM25 DF/N | 106/106 | _unchanged_ | _unchanged_ | _unchanged_ | Done |
| **10.4 Durability Bench & Fuzzing** | `tdb_bench --durable/--all`, SQL property fuzzer, torn-WAL crash injector | 108/108 | _unchanged_ | _unchanged_ | _unchanged_ | Done |
| **10.5 Online Backup & WASM** | `BACKUP TO`, `Database::backup_to`, `tdb backup`, `-DTDB_BUILD_WASM=ON` | 109/109 | _unchanged_ | _unchanged_ | 10/10 | Done |
| **10.6 Docs Refresh** | `USP.md`, `CONTEXT.md`, `upcoming/ROADMAP_TO_10.md`, `docs/tdb.1` | 109/109 | 35/35 | 0 errors | 10/10 | Done |

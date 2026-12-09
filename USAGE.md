# TinyDB Executable & Usage Guide

TinyDB (`tinydb`) is a standalone, embedded, ACID-compliant relational SQL database CLI written in C++23 with zero external runtime dependencies.

---

## 1. Building & Installing the Executable

A Release build of the `tinydb` executable is built at:

```text
build/release/tinydb
```

### Build from Source (Release)

If you need to rebuild the optimized Release executable:

```sh
cmake -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build/release --target tinydb -j
```

*(If `BUILD_TESTING=ON` is desired, use `cmake --preset release && cmake --build --preset release` — requires network access on first configure to fetch GoogleTest.)*

### Install `tinydb` to Your `PATH`

`CMakeLists.txt` includes standard `GNUInstallDirs` install rules for the `tinydb` executable:

```sh
# Install to user-local bin (~/.local/bin/tinydb)
cmake --install build/release --prefix ~/.local

# Or install system-wide (/usr/local/bin/tinydb)
sudo cmake --install build/release --prefix /usr/local
```

Once installed in a directory on your `PATH`, you can invoke `tinydb` directly instead of `./build/release/tinydb`.

### Companion Executables & Tests

| Target | Path (Debug build) | Purpose |
| :--- | :--- | :--- |
| `tinydb` | `build/release/tinydb` | Main SQL CLI & interactive REPL |
| `tinydb_bench` | `cmake-build-debug/tinydb_bench` | Storage & B+ Tree performance benchmarks |
| `tinydb_quickstart` | `cmake-build-debug/tinydb_quickstart` | Embedded C++23 API example |

Run the full test suite:

```sh
ctest --test-dir cmake-build-debug --output-on-failure
```

---

## 2. Running the Executable (CLI Options)

```text
tinydb [--db <path>] [--exec "<sql>"] [--version] [--help]
```

| Flag | Description |
| :--- | :--- |
| `--db <path>` | Path to the database file. Creates a new database if it does not exist. Defaults to `tinydb.db` in the current working directory. |
| `--exec "<sql>"` | Execute one or more semicolon-separated SQL statements non-interactively and exit. When multiple statements are provided, all are executed in order and the final statement's result is printed. |
| `--version`, `-v` | Print the TinyDB version (`TinyDB 0.1.0`) and exit. |
| `--help`, `-h` | Print CLI usage help and exit. |

### Exit Codes

- `0`: Command(s) succeeded or `--help` / `--version` requested.
- `1`: Invalid CLI arguments, failure to open the database, or SQL execution error in `--exec` mode.

### Execution Modes

#### A. Interactive REPL Mode

Launch without `--exec` to enter the interactive SQL shell:

```sh
./build/release/tinydb --db mydata.db
```

- **Prompts**:
  - `tinydb (<db>) > ` — Ready for a new SQL statement or dot/slash-command (shows the active database filename, e.g. `tinydb (mydata.db) > `).
  - `tinydb (<db>)* > ` — Inside an active explicit transaction (`BEGIN;`).
  - `   ...> ` — Multi-line SQL continuation (waiting for `;`).
- Terminate SQL statements with `;`. Multi-line SQL statements are supported.
- On clean exit (`.exit`, `.quit`, or `EOF` / `Ctrl+D`), TinyDB flushes dirty pages and checkpoints the Write-Ahead Log (WAL).

#### B. One-Shot (`--exec`) Mode

Ideal for shell scripts and quick queries:

```sh
./build/release/tinydb --db mydata.db --exec "CREATE TABLE users (id INT PRIMARY KEY, name VARCHAR(64) NOT NULL);"
./build/release/tinydb --db mydata.db --exec "INSERT INTO users VALUES (1, 'Alice'), (2, 'Bob');"
./build/release/tinydb --db mydata.db --exec "SELECT * FROM users ORDER BY id ASC;"
```

#### C. SQL Script / Piped Input Mode

Redirect a `.sql` file (which may contain both SQL statements and dot-commands) into `tinydb`:

```sh
./build/release/tinydb --db sample.db < examples/sample.sql
```

---

## 3. Interactive REPL Dot-Commands & Slash-Commands

Dot-commands (`.`) and slash-commands (`/`) must start at the beginning of a line (outside an unfinished multi-line SQL statement) and do **not** end with `;`.

### Dot-Commands (`.`)

| Command | Arguments | Description |
| :--- | :--- | :--- |
| `.tables` | None | List all tables currently in the database. |
| `.schema` | `[table]` | Print the `CREATE TABLE` and `CREATE [UNIQUE] INDEX` DDL statements for a specific `table`, or for all tables if omitted. |
| `.checkpoint` | None | Flush all dirty buffer pool pages to disk and checkpoint/truncate the WAL. |
| `.stats` | None | Print engine metrics: `db_path`, `pages`, `wal_bytes`, `tables`, `buffer_pool_frames`, `buffer_hits`, `buffer_misses`, `buffer_hit_ratio`, `buffer_evictions`, `disk_pages_read`, `disk_pages_written`, and `active_transaction`. |
| `.help` | None | Display the REPL dot-command summary. |
| `.exit` / `.quit` | None | Cleanly checkpoint and exit the REPL. |

### Slash-Commands (`/`)

| Command | Aliases | Arguments | Description |
| :--- | :--- | :--- | :--- |
| `/clear` | `/cls` | None | Clear the terminal screen. |
| `/connect` | — | `<path>` | Open or switch to another database file mid-session (checkpoints the current DB first). |
| `/desc` | `/describe` | `<table>` | Display a formatted table of columns, types, nullability, and keys/indexes. |
| `/indexes` | `/idx` | `[table]` | List all B+ Tree indexes (index name, table, column, type, uniqueness, root page). |
| `/count` | — | `[table]` | Show row counts for one table or all tables. |
| `/explain` | — | `<sql>` | Show the Volcano execution plan (`IndexScan` vs `SeqScan`, `Filter`, `Sort`, `Limit`) without executing the SQL. |
| `/dump` | — | `[table] [file.sql]` | Export `CREATE TABLE`, `CREATE INDEX`, and `INSERT INTO ...` SQL statements to stdout or a `.sql` file. |
| `/format` | — | `<table\|csv\|json>` | Switch query result output format between Unicode `table` (default), `csv`, and `json`. |
| `/timing` | — | `[on\|off]` | Toggle or display per-query execution timing and summary footers. |
| `/wal` | — | None | Display WAL LSNs (`next_lsn`, `flushed_lsn`, `wal_bytes`) and startup recovery statistics. |
| `/history` | `/hist` | `[clear]` | Show numbered SQL statements executed in the current session, or clear them with `clear`. |
| `/run` | `/source` | `<file.sql>` | Execute SQL statements and commands from a `.sql` script file inside the REPL. |
| `/export` | — | `<file.csv> <sql>` | Execute a `SELECT` query and export the result rows to an RFC-4180 CSV file. |
| `/help` | `/?` | None | Display the slash-command summary. |
| `/exit` | `/quit` | None | Cleanly checkpoint and exit the REPL. |

---

## 4. Commands & Snippets at the `tinydb>` Prompt

Once you start the executable (`./build/release/tinydb` or `./build/release/tinydb --db mydata.db`) and see the `tinydb> ` prompt, you can enter any of the following dot-commands or SQL snippets directly.

### Session & Inspection Commands (`.` and `/`)

```text
tinydb> .help
tinydb> /help
tinydb> /clear
tinydb> /connect examples/abc.db
tinydb> .tables
tinydb> /desc users
tinydb> /indexes
tinydb> /count
tinydb> /explain SELECT * FROM users WHERE id = 1;
tinydb> /format json
tinydb> /timing off
tinydb> /wal
tinydb> /dump users backup_users.sql
tinydb> .schema users
tinydb> /history
tinydb> /run examples/sample.sql
tinydb> /export users.csv SELECT id, name, score FROM users ORDER BY id ASC;
tinydb> .stats
tinydb> .checkpoint
tinydb> .exit
```

*(You can also use `.quit`, `/exit`, or `/quit`.)*

### Creating Tables & Indexes (DDL)

```sql
-- Create a table with a primary key and constraints
CREATE TABLE users (
    id INT PRIMARY KEY,
    name VARCHAR(64) NOT NULL,
    email VARCHAR(128),
    score DOUBLE,
    active BOOL
);

-- Create a table only if it does not already exist
CREATE TABLE IF NOT EXISTS logs (id INT PRIMARY KEY, msg TEXT);

-- Create a secondary B+ Tree index (speeds up WHERE lookups & range scans)
CREATE INDEX idx_users_score ON users (score);

-- Create a UNIQUE secondary index
CREATE UNIQUE INDEX idx_users_email ON users (email);

-- Drop a table (and its indexes)
DROP TABLE IF EXISTS logs;
```

### Inserting Rows

```sql
-- Insert a single row (all columns in schema order)
INSERT INTO users VALUES (1, 'Alice', 'alice@example.com', 95.5, true);

-- Insert multiple rows in one statement
INSERT INTO users VALUES
    (2, 'Bob', 'bob@example.com', 82.0, true),
    (3, 'Charlie', NULL, 64.5, false),
    (4, 'Diana', 'diana@example.com', 91.0, true);

-- Insert with an explicit column list (unspecified nullable columns default to NULL)
INSERT INTO users (id, name) VALUES (5, 'Eve');
```

### Querying Data (`SELECT`)

```sql
-- Select all rows and columns
SELECT * FROM users;

-- Filter with equality (uses Primary Key B+ Tree index scan)
SELECT id, name, score FROM users WHERE id = 1;

-- Range scan on an indexed column
SELECT name, score FROM users WHERE score >= 80.0 AND score <= 95.0;

-- Check for NULL / NOT NULL
SELECT id, name FROM users WHERE email IS NULL;
SELECT id, name FROM users WHERE email IS NOT NULL;

-- Boolean logic (AND, OR, NOT) and inequality (!= or <>)
SELECT id, name FROM users WHERE active = true AND NOT (score < 85.0);
SELECT id, name FROM users WHERE name <> 'Eve';

-- Arithmetic expressions and column aliases (AS)
SELECT name, score * 1.1 AS boosted_score FROM users WHERE score IS NOT NULL;

-- Sorting (ASC / DESC) and limiting results
SELECT id, name, score FROM users ORDER BY score DESC, id ASC LIMIT 3;
```

### Updating & Deleting Rows

```sql
-- Update specific rows
UPDATE users SET score = score + 5.0, active = true WHERE id = 3;

-- Update all rows
UPDATE users SET active = true;

-- Delete matching rows
DELETE FROM users WHERE id = 5;

-- Delete all rows in a table
DELETE FROM users;
```

### Transactions (`BEGIN` / `COMMIT` / `ROLLBACK`)

When you run `BEGIN;`, the prompt changes from `tinydb> ` to `tinydb*> ` to indicate an active transaction:

```sql
-- Commit changes durably to the WAL
BEGIN;
INSERT INTO users VALUES (6, 'Frank', 'frank@example.com', 77.0, true);
UPDATE users SET score = 80.0 WHERE id = 6;
COMMIT;

-- Roll back changes (restores prior state via ARIES undo/CLRs)
BEGIN;
DELETE FROM users WHERE id = 1;
SELECT * FROM users WHERE id = 1;
ROLLBACK;
SELECT * FROM users WHERE id = 1;
```

---

## 5. Supported SQL Reference

SQL keywords and identifiers are case-insensitive. Single-line comments starting with `--` are supported.

### Data Types

| SQL Type | Aliases | Storage / Notes |
| :--- | :--- | :--- |
| `INT` | `INTEGER`, `BIGINT`, `INT64` | 64-bit signed integer |
| `DOUBLE` | `FLOAT`, `REAL` | 64-bit IEEE-754 floating-point number |
| `VARCHAR` / `VARCHAR(N)` | `TEXT`, `STRING`, `CHAR` | Variable-length UTF-8 string |
| `BOOL` | `BOOLEAN` | Boolean (`true` / `false`) |
| `NULL` | — | SQL null value |

### Data Definition Language (DDL)

```sql
-- Create a table with optional IF NOT EXISTS and column constraints
CREATE TABLE [IF NOT EXISTS] table_name (
    col1 INT PRIMARY KEY,
    col2 VARCHAR(64) NOT NULL,
    col3 DOUBLE,
    col4 BOOL
);

-- Drop a table and its associated indexes
DROP TABLE [IF EXISTS] table_name;

-- Create a B+ Tree secondary index (optionally UNIQUE)
CREATE [UNIQUE] INDEX index_name ON table_name (column_name);
```

### Data Manipulation Language (DML)

```sql
-- Insert one or more rows (optional explicit column list)
INSERT INTO table_name [(col1, col2, ...)]
VALUES (val1, val2, ...), (val3, val4, ...);

-- Query rows with projection, aliases, filtering, sorting, and limit
SELECT * | expr [AS alias], ...
FROM table_name
[WHERE predicate]
[ORDER BY col_name [ASC | DESC], ...]
[LIMIT count];

-- Update matching rows
UPDATE table_name
SET col1 = expr1, col2 = expr2, ...
[WHERE predicate];

-- Delete matching rows
DELETE FROM table_name
[WHERE predicate];
```

> **Note:** When a `WHERE` clause includes equality (`=`) or range (`<`, `<=`, `>`, `>=`) predicates on an indexed column (including `PRIMARY KEY`), TinyDB's planner automatically selects an `IndexScan` over the B+ Tree and displays `index scan` in the query summary.

### Expressions & Operators

| Category | Operators |
| :--- | :--- |
| **Comparison** | `=`, `!=`, `<>`, `<`, `<=`, `>`, `>=`, `IS NULL`, `IS NOT NULL` |
| **Logical** | `AND`, `OR`, `NOT` (standard SQL 3-valued `NULL` logic) |
| **Arithmetic** | `+`, `-`, `*`, `/`, `%`, unary `-`, unary `+` |
| **Grouping** | `( ... )` parentheses for explicit precedence |

### Transaction Control Language (TCL)

Statements outside an explicit transaction run in auto-commit mode. Use explicit transactions to group multiple DML/DDL operations atomically:

```sql
BEGIN;              -- or: BEGIN TRANSACTION;
-- ... INSERT / UPDATE / DELETE / DDL ...
COMMIT;             -- or: COMMIT TRANSACTION; (durable WAL flush)
-- or:
ROLLBACK;           -- or: ROLLBACK TRANSACTION; (undoes changes via CLRs)
```

*(Nested `BEGIN` statements are not supported.)*

---

## 6. End-to-End Example

```sh
# 1. Start an interactive session with a new database file
./build/release/tinydb --db store.db
```

Inside the REPL:

```sql
CREATE TABLE products (
    id INT PRIMARY KEY,
    name VARCHAR(64) NOT NULL,
    price DOUBLE NOT NULL,
    in_stock BOOL
);

CREATE INDEX idx_price ON products (price);

INSERT INTO products VALUES
    (1, 'Keyboard', 129.99, true),
    (2, 'Monitor', 399.50, true),
    (3, 'USB-C Hub', 45.00, false);

SELECT id, name, price
FROM products
WHERE price >= 50.0 AND in_stock = true
ORDER BY price ASC
LIMIT 10;

BEGIN;
UPDATE products SET price = price * 0.9 WHERE id = 1;
ROLLBACK;

.tables
.schema products
.stats
.exit
```

`cmake --build build/release --target tinydb
cmake --install build/release --prefix ~/.local`

# TinyDB — Unique Selling Points (USPs)

TinyDB is a standalone, embedded, transactional relational database engine written completely from scratch in **C++23** with zero external runtime dependencies. It provides atomic, consistent, and durable transactions (via WAL and ARIES-style crash recovery) under a single-active-transaction embedded model. Below are the core engineering and product USPs grounded directly in the codebase.

---

## 1. Zero-Dependency C++23 Embedded Engine (`std::expected` Error Model)
- **Zero external runtime dependencies**: Built purely on the C++23 standard library (`CMakeLists.txt`).
- **Exception-free error handling**: Every storage, transaction, index, and query layer returns `Result<T> = std::expected<T, Error>` with typed `ErrorCode` values (`include/tinydb/common/status.hpp`).
- **Dual-mode delivery**: Usable both as an embeddable C++23 static library (`tinydb::core` via `Database::open` / `Database::execute`) and as a standalone CLI binary (`tinydb`).

---

## 2. True ARIES-Style Crash Recovery & CRC32-Protected Binary WAL
- **Full Write-Ahead Logging**: Binary WAL records (`BEGIN`, `INSERT`, `UPDATE`, `DELETE`, `COMMIT`, `ABORT`, `CLR`, `CHECKPOINT`) with **Compensation Log Records (CLRs)** and `undo_next_lsn` chaining (`include/tinydb/transaction/wal_manager.hpp`).
- **STEAL / NO-FORCE Buffer Management**: `BufferPool` enforces the WAL write-ahead rule through `LogFlusher::flush_to(LSN)` before any dirty page can be flushed or evicted (`include/tinydb/storage/buffer_pool.hpp`).
- **Torn-Write Resilience**: Startup 3-phase Analysis / Redo / Undo recovery tolerates torn WAL tail writes and abrupt process crashes, verified by dedicated crash-recovery tests (`CrashRecovery.*`).

---

## 3. Slotted-Page Storage with Forwarding Pointers & Online Compaction
- **4096-byte `SlottedPage` architecture**: 28-byte page header, 4-byte slot directory growing forward, and tuple payloads growing backward (`include/tinydb/storage/slotted_page.hpp`).
- **Stable `RID`s across updates**: Supports in-place updates, tombstone deletion (`SLOT_FLAG_TOMBSTONE`), and **forwarding pointers** (`SLOT_FLAG_FORWARDED`) when an updated tuple outgrows its original page.
- **SlotID-preserving compaction**: `SlottedPage::compact()` reclaims fragmented space without invalidating existing `(PageID, SlotID)` record IDs.

---

## 4. RAII Page-Latched Buffer Pool with Built-In Observability
- **Scoped RAII page guards**: `ReadPageGuard` (shared) and `WritePageGuard` (exclusive) automatically unpin and release page latches on scope exit (`include/tinydb/storage/buffer_pool.hpp`).
- **Live telemetry**: Tracks `buffer_hits`, `buffer_misses`, hit ratio, `buffer_evictions`, `pages_read`, `pages_written`, and WAL size—accessible programmatically via `Database::stats()` and interactively via `.stats`.

---

## 5. Disk-Backed B+ Tree Indexes with Unique/Non-Unique Keys & Range Scans
- **Multi-type persistent keys**: Supports single-column `INT64`, `DOUBLE`, and `VARCHAR` keys on disk-backed internal and doubly-linked leaf pages (`include/tinydb/index/bplus_tree.hpp`).
- **Unique & non-unique indexes**: Enforces `PRIMARY KEY` / `UNIQUE INDEX` uniqueness and supports duplicate keys in non-unique indexes via internal `(key, RID)` tie-breaking order.
- **Full dynamic maintenance & range scans**: Supports recursive splits, underflow borrowing/merges, and inclusive/exclusive `RangeIterator` scans (`=`, `<`, `<=`, `>`, `>=`).

---

## 6. Automatic Index Selection in a Pull-Based Volcano SQL Engine
- **Volcano iterator pipeline**: Pull-based execution model (`SeqScanExecutor`, `IndexScanExecutor`, `FilterExecutor`, `Project`, `Sort`, `Limit`, `Insert`, `Update`, `Delete`) (`include/tinydb/query/executor.hpp`).
- **Cost-free index optimization**: Automatically selects `IndexScanExecutor` when `WHERE` predicates match an indexed column and reports `index scan` alongside sub-millisecond (`µs`/`ms`) timing.
- **Persistent Page-0 catalog & 3-valued SQL logic**: Stores table and index metadata on `CATALOG_PAGE_ID = 0` and evaluates `AND`, `OR`, `NOT`, `IS NULL`, `IS NOT NULL`, and arithmetic expressions with standard SQL 3-valued `NULL` semantics.

---

## 7. Developer-Friendly Multi-Line Interactive CLI
- **Readable output**: Unicode box-drawn result tables, type-aware column alignment, and per-query timing.
- **Transaction-aware & multi-line**: Prompt switches from `tinydb>` to `tinydb*>` inside an active transaction, with raw-TTY **multi-line editing and cross-line Backspace** (`main.cpp`).
- **Scriptable & inspectable**: Supports one-shot `--exec` execution, piped `.sql` scripts, and inspection dot-commands (`.tables`, `.schema`, `.checkpoint`, `.stats`).

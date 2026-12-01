# TinyDB Architecture

TinyDB is an embedded, ACID-compliant, SQLite-style relational database engine written in C++23 with zero external runtime dependencies.

## 1. Layered Architecture

TinyDB enforces a strict acyclic layering across its modules:

```text
┌──────────────────────────────────────────────────────────┐
│                 CLI REPL / Embedded API                  │
│          main.cpp  •  tinydb::Database                   │
├──────────────────────────────────────────────────────────┤
│           Query Compilation & Volcano Executor           │
│     Lexer  •  Parser / AST  •  Catalog  •  Executors     │
├────────────────────────────┬─────────────────────────────┤
│     Disk-Backed B+ Tree    │   WAL & ACID Transactions   │
│      tinydb::index         │     tinydb::transaction     │
├────────────────────────────┴─────────────────────────────┤
│               Storage Engine & Buffer Pool               │
│     DiskManager  •  SlottedPage  •  BufferPool (Clock)   │
├──────────────────────────────────────────────────────────┤
│                    Common Foundation                     │
│       types  •  status/Result  •  config  •  Serializer  │
└──────────────────────────────────────────────────────────┘
```

All error paths propagate explicitly via `tinydb::Result<T>` (`std::expected<T, Error>`) with typed `ErrorCode` values (`IOError`, `CorruptPage`, `OutOfMemory`, `KeyNotFound`, `DuplicateKey`, `SyntaxError`, `SemanticError`, `ConstraintViolation`, `TxAborted`, `InvalidArgument`).

---

## 2. On-Disk File & Page Layouts

A TinyDB database consists of two files:
- `<name>.db` — fixed-size **4096-byte** pages (`PAGE_SIZE = 4096`).
- `<name>.db.wal` — sequential Write-Ahead Log containing CRC32-verified binary log records.

### Universal Page LSN Convention
Every page type (Catalog, Heap `SlottedPage`, and B+ Tree node) places its 8-byte little-endian `LSN` at byte offset `0..7`. This enables `BufferPool` to enforce the Write-Ahead Logging rule uniformly for every dirty page without inspecting page-specific schemas.

### 2.1 Heap Slotted Page (`SlottedPage`)

```text
Offset 0                                                       Offset 4096
┌──────────────────────────────┬──────────────┬──────────┬──────────────┐
│ Header (28 bytes)            │ Slot Array → │  Free    │ ← Tuples     │
│ lsn(8) page_id(4) next(4)    │ [off,len]×N  │  Space   │   (packed    │
│ prev(4) slots(2) fso(2)      │ (4 B/slot)   │          │   backward)  │
│ flags(2) reserved(2)         │              │          │              │
└──────────────────────────────┴──────────────┴──────────┴──────────────┘
```

- **Slot Directory**: Each 4-byte slot stores `{uint16_t offset, uint16_t raw_length}`:
  - Bit 15 (`0x8000`): `TOMBSTONE` (deleted tuple).
  - Bit 14 (`0x4000`): `FORWARDED` (relocated pointer).
  - Bits 0–13 (`0x3FFF`): tuple payload byte length.
- **Updates & Compaction**:
  - Shrinking or equal-size updates overwrite tuple bytes in place.
  - Growing updates allocate fresh space at `free_space_offset`, compacting fragmented tombstones on demand while preserving every `SlotID`.
  - If a growing tuple still exceeds page capacity, `UpdateExecutor` tombstones the old slot, inserts the updated tuple on a new heap page, and updates all affected B+ Tree index entries.

### 2.2 Catalog Page (`Page 0`)

- **Header (24 bytes)**: `lsn(8)`, `magic("TDB1", 4)`, `format_version(2)`, `flags(2)`, `next_catalog_page_id(4)`, `payload_length(4)`.
- **Payload**: Little-endian serialized metadata for all tables (`name`, `first_heap_page_id`, `last_heap_page_id`, column definitions, and B+ Tree index descriptors).
- If catalog metadata exceeds 4072 bytes, it transparently chains into overflow pages (`lsn(8)`, `next_page_id(4)`, continuation bytes).

---

## 3. Buffer Pool & Clock Eviction

`storage::BufferPool` manages a fixed array of 4096-byte page frames (`DEFAULT_BUFFER_POOL_SIZE = 128`), each protected by a `std::shared_mutex`, a reference counter (`pin_count`), an atomic `is_dirty` flag, and a second-chance `ref_bit`:

- **RAII Page Guards**:
  - `ReadPageGuard` acquires a shared page latch and pins the frame; destruction unlocks and unpins.
  - `WritePageGuard` acquires an exclusive page latch, pins the frame, and automatically marks the frame dirty before unlocking and unpinning.
- **Clock (Second-Chance) Replacer**:
  - On cache miss with no free frames, the clock hand sweeps up to `2 × N` frames: skipping pinned frames (`pin_count > 0`), clearing `ref_bit` on a first pass, and evicting the first unpinned frame with `ref_bit == false`.
  - If all frames are pinned, returns `ErrorCode::OutOfMemory`.
- **WAL Rule Enforcement**:
  - Before writing any dirty page to `DiskManager` (during eviction or explicit flush), `BufferPool` reads `page_lsn` at offset `0..7` and invokes `LogFlusher::flush_to(page_lsn)` so log records always reach disk prior to dirty data pages.

---

## 4. Write-Ahead Logging & ARIES Crash Recovery

### 4.1 Binary WAL Format

Each log record (`BEGIN`, `INSERT`, `UPDATE`, `DELETE`, `COMMIT`, `ABORT`, `CLR`, `CHECKPOINT`) is encoded in little-endian with a 60-byte fixed header + variable `before_image` / `after_image` + trailing **IEEE 802.3 CRC32** checksum:

```text
[WAL_MAGIC(4)][total_len(4)][lsn(8)][prev_lsn(8)][txn_id(8)]
[type(1)][clr_action(1)][undo_next_lsn(8)][page_id(4)][slot_id(2)]
[before_len(4)][before_image...][after_len(4)][after_image...][crc32(4)]
```

- Heap tuple mutations log physiological `(page_id, slot_id, before_image, after_image)` records.
- Structural mutations (page initialization, catalog metadata updates, and B+ Tree node splits/merges) log atomic full-page images (`slot_id = FULL_PAGE_SLOT`), ensuring index and catalog consistency across crashes and rollbacks.
- On recovery, WAL scanning validates magic, record length, and CRC32 sequentially, stopping cleanly before any torn or corrupted tail record left by a mid-write power failure.

### 4.2 ACID Transactions & Checkpointing

- **Commit**: Appends `COMMIT` record and forces WAL sync (`fsync`) up to `commit_lsn` (**No-Force** policy — dirty data pages do not need to be flushed at commit time).
- **Abort / Rollback**: Walks `Transaction::write_set` in reverse order, applies inverse page mutations, appends a `CLR` (Compensation Log Record) with `undo_next_lsn` for every undone step, updates `page_lsn = clr_lsn`, and flushes an `ABORT` record.
- **Checkpoint**: Flushes WAL and all dirty buffer pool pages to disk. When no active transactions remain, truncates prior WAL records and writes a single 60-byte `CHECKPOINT` marker carrying the current monotonic LSN and TxnID watermarks so future restarts never reuse prior LSNs.

### 4.3 ARIES 3-Phase Startup Recovery (`TransactionManager::recover()`)

1. **Analysis**: Scans valid WAL records, constructing the `dirty_page_table` (`PageID -> rec_lsn`), identifying loser transactions (active at crash without `COMMIT` or `ABORT`), and advancing `next_lsn_` and `next_txn_id_` past the highest seen values.
2. **Redo**: Starting from `min(rec_lsn)` in `dirty_page_table`, replays every `INSERT`, `UPDATE`, `DELETE`, and `CLR` record whose `record.lsn > page.lsn`, reconstructing both committed and stolen pages to crash-time state.
3. **Undo**: Places all loser transactions' `last_lsn` into a max-heap ordered by LSN. Pops the highest LSN, skips already-undone steps via `CLR::undo_next_lsn`, reverses uncommitted mutations in strict reverse-LSN order while emitting `CLR` records, and appends an `ABORT` record once each loser reaches `BEGIN`.

---

## 5. Disk-Backed B+ Tree Index

`index::BPlusTree` stores internal routing nodes and doubly-linked leaf pages inside 4KB buffer pool pages:

- **Composite Separator Keys**: Every internal separator and leaf entry is ordered by `(Value key, RID rid)`. This guarantees strictly unique separators even for non-unique secondary indexes with many duplicate keys, maintaining `O(log N)` point lookups and exact `(key, RID)` deletions without linear sibling scans.
- **Primary Key Indexes**: `CREATE TABLE` automatically creates a unique B+ Tree index (`__pk_<table>`) on the `PRIMARY KEY` column.
- **Splits & Merges**:
  - Inserting past a node's byte capacity (or configured `max_order`) splits leaves/internals recursively upward and updates the catalog root pointer via a callback whenever a new root is allocated.
  - Deleting below the underflow threshold attempts left/right sibling redistribution (borrowing) first, then merges with a sibling and collapses single-child internal roots.
- **Range Scans**: `BPlusTree::range_scan(low, high, low_inclusive, high_inclusive)` descends once to the starting leaf and streams entries across doubly-linked `next_page_id` pointers without holding persistent buffer pool pins across caller operations.

---

## 6. SQL Compiler & Volcano Execution Pipeline

1. **Lexer (`query::Lexer`)**: Tokenizes case-insensitive SQL keywords, identifiers, quoted strings (`''` escaping), numeric/boolean/NULL literals, comments (`--`, `/* */`), and operators with 1-based line/column diagnostics.
2. **Parser (`query::Parser`)**: Recursive-descent parser enforcing standard SQL precedence (`OR < AND < NOT < comparisons / IS [NOT] NULL < +,- < *,/,% < unary < primary`).
3. **Planner (`QueryEngine::build_scan_executor`)**: Flattens top-level `AND` conjuncts in `WHERE` clauses, detects indexable equality or range bounds on any indexed column (preferring equality over range), and automatically selects `IndexScanExecutor` over `SeqScanExecutor`, keeping `FilterExecutor` above to evaluate any remaining predicates.
4. **Volcano Pull Iterators (`Executor::init()`, `Executor::next()`)**:
   ```text
   LimitExecutor
     └── ProjectExecutor
           └── SortExecutor (optional)
                 └── FilterExecutor (optional)
                       └── IndexScanExecutor | SeqScanExecutor
   ```
   DML operators (`InsertExecutor`, `UpdateExecutor`, `DeleteExecutor`) materialize target `(RID, Tuple)` pairs before mutation to prevent the Halloween problem, validate types and constraints, log every mutation to WAL under the active transaction (auto-committing standalone statements when not inside `BEGIN...COMMIT`), and maintain all table B+ Tree indexes atomically.

# LiveTrades Engine — Deep Dive, Eviction Policy & Cold Path Guide

Complete technical reference for `core/LiveTrades`: how ingestion, SPSC handoff, memory layout, indexing, query execution, eviction, and the cold path work today — **and** what still needs to be built before running in production.

Related docs:
- [ARCHITECTURE.md](./ARCHITECTURE.md) — concise architecture & build overview.
- [SOURCE_TABLES.md](./SOURCE_TABLES.md) — SQL parameter, column, enum, and parity reference.

---

## 1. End-to-End Architecture (Today vs Production)

```mermaid
flowchart LR
    subgraph Cold["Cold Store & Config (TCP / ODBC)"]
        SQL["SQL Server (Friskit)\ndbo.tbTradeBook\ndbo.Config_DealerMap"]
        ARC["Future Archive / OLAP\n(ClickHouse / Parquet /\nPartitioned SQL)"]
    end

    subgraph Producer["Producer / Ingress Thread (Core 0)"]
        POLL["SqlTradePoller\n(pooled TCP, prepared\nWHERE inID > ?)"]
        LIVE["Future Live Feed\n(SHM SPSC / TCP SBE /\nAeron / UDP Mcast+TCP)"]
        MAP["CodeMapper\n(string codes -> uint32)"]
    end

    subgraph IPC["Lock-Free Handoff"]
        RING["SpscRingBuffer\n(alignas(64), acquire/release,\nfixed-size TradeWireMsg)"]
    end

    subgraph Hot["Single-Writer Engine (Core 2, RAM)"]
        ENG["rms::trades::Engine\nrows_ + rowByInId_\n+ StringPool\n+ 4 Posting Lists"]
        QRY["queryTrades()\n(on-demand TradePage,\nno query cache)"]
    end

    subgraph Out["Read & Async Cold Path (To Build)"]
        ROUTER["API Query Router\n(hot window + cold fallthrough)"]
        WRITER["Async Cold Writer\n(batch drain -> persistedInId)"]
    end

    SQL -->|"TCP / ODBC\n(startup + poll)"| POLL --> MAP --> RING
    LIVE -.->|"production swap"| MAP
    RING --> ENG
    ENG --> QRY --> ROUTER
    SQL -.->|"historical / older cursor"| ROUTER
    ENG -.->|"sequential drain\n(179 M rows/s)"| WRITER -.-> SQL & ARC
```

**Design principle:** Swapping from ODBC polling to a live OMS / drop-copy / exchange feed only replaces the **producer** side of `SpscRingBuffer`. `Engine` and `queryTrades()` do not change.

---

## 2. File-by-File Walkthrough

| Path | Layer | Role | Thread Ownership |
|---|---|---|---|
| `types/types.hpp` | Types | ID aliases (`StrId`, `DealerId`, `BrokerId`, `GroupId`, `ScripId`, `ExchId`), `Px4`, enums (`UserRole`, `OptType`, `FieldId`, `FilterOp`, `SortDir`), `nullBit()`, `isStringField()`, `FilterPred`, `SortKey`, `CursorValue`, `IntHash64` (SplitMix64). | Immutable / header-only |
| `rows/rows.hpp` | Data | Fixed-size 25-column `TradeRow` (`120 B` on x64 MSVC), `TradeInput` (`std::string` fields), `isFieldNull()`, `setFieldNull()`, `getFieldI64()`. | Value structs |
| `rows/string_pool.hpp` | Data | Append-only string interner storing exact display strings (`strings_`), ASCII-lowercased mirrors (`lower_`), and exact dedup map (`toId_`). ID `0` = `""` / NULL. | Writer only (no locks) |
| `engine/query_service.hpp` | Contract | `TradeQuery` (typed `GetAllTrades_V3` inputs) and `TradePage` (`rowIndices`, cursors, flags, `totalRecords`). | Value structs |
| `engine/engine.hpp` | Core API | `EngineStats` and `Engine` container ownership / public API. | Single writer |
| `engine/engine.cpp` | Write Path | `setGroupDealers()`, `reserve()`, `onTrade(TradeInput)`, `onTrade(TradeRow)`, `allowRole()`. | Single writer |
| `engine/query_service.cpp` | Read Path | `queryTrades()`: order normalization, filter/cursor compilation, candidate selection, fast path, bounded-heap general path, `BACKWARD` reversal, cursor emission. | Needs external sync vs writer (see Section 8) |
| `ingest/spsc_ring.hpp` | IPC | Cache-line-padded lock-free `SpscRingBuffer<T, Capacity>` (power-of-two mask, cached peer indices, acquire/release ordering). | 1 producer, 1 consumer |
| `ingest/sql_poller.{hpp,cpp}` | Ingest | Pure C++14 Windows ODBC connector (`odbc32.lib`): `.env` loader, `SQL_CP_ONE_PER_HENV` pooling, persistent TCP connection, prepared `WHERE inID > ?` batch fetch (`SQL_ATTR_ROW_ARRAY_SIZE = 256`), real Fitmind column parsers, `CodeMapper`, `safetyOverlap`, reconnect backoff. | Producer thread |
| `tests/sql_poller_test.cpp` *(gitignored)* | CLI Tool | Terminal harness supporting poller flags (`--polls`, `--interval-ms`, `--batch`, `--overlap`, `--retries`, `--connect-timeout`, `--test-pool`, `--test-overlap`), spike replay (`--spike`, `--rate`), and SP-like `GetAllTrades_V3` flags (`--userrole`/`--role`, `--usercode`/`--user`, `--filter`, `--sort`, `--limit`, `--dir`, `--pages`, `--cursor`, `--show`). | Test binary |

---

## 3. Detailed Write Path & Memory Layout

### 3.1 `TradeRow` (Exact 25 Columns, `120 B` on x64 MSVC)
- All 11 variable-length string columns (`TradeNum`, `OrderNum`, `TerminalId`, `CtclId`, `AlgoId`, `MemberCode`, `ScripDesc`, `MainTradeId`, `SecurityType`, `RefText`, `CustomId`) are stored as 32-bit `StrId`s.
- Prices (`StrikePrice`, `TradePrice`) use `Px4` (`int64_t`, scaled × 10⁴) for exact integer comparison.
- SQL NULL state uses a single 32-bit `nullMask` (`bit i = 1` for `FieldId == i`).
- All rows live contiguously in `std::vector<TradeRow> rows_`.

### 3.2 `StringPool` Interning
- `intern(s)` returns `kEmptyStrId` (`0`) for `""`.
- Otherwise checks `toId_` (case-sensitive exact match). On miss, appends `s` to `strings_`, appends ASCII-lowercased copy to `lower_`, and inserts into `toId_`.
- **Consequence:** Case-insensitive filtering (`Eq`, `Contains`, `StartsWith`) and sorting (`StringPool::compareCI`) avoid allocating or lowercasing strings during queries.
- **Hidden cost:** Every **unique** string allocates 2 `std::string`s + 1 `unordered_map` node and is **never freed** while `Engine` lives.

### 3.3 `onTrade()` Execution Flow
1. **Fast duplicate guard (before string interning):**
   - If `hasAnyRow_ && inId <= maxInId_`, check `rowByInId_.find(inId)`.
   - On hit: increment `stats_.duplicateTrades`, return `false`.
   - For `onTrade(const TradeInput&)`, this happens **before** calling `pool_.intern(...)`, so replayed duplicates never allocate string memory.
2. **Monotonicity guard (`dateTimeMonotonic_`):**
   - Starts `true`. Permanently flips to `false` if:
     - First row has `FieldId::DateTime` marked NULL.
     - Any later row has `dateTime < lastDateTime_`, `(dateTime == lastDateTime_ && inId < maxInId_)`, or `DateTime` NULL (also increments `stats_.outOfOrderDates`).
3. **Append & index:**
   - `idx = rows_.size()`, push row to `rows_`.
   - Insert `(inId, idx)` into `rowByInId_`.
   - Update `maxInId_`, `lastDateTime_`, `hasAnyRow_ = true`.
   - Append `idx` to all 4 secondary posting lists: `byDealer_[userId]`, `byBroker_[accountCode]`, `byExch_[exchange]`, `byScrip_[scripCode]`.
   - Increment `stats_.appliedTrades`.
4. **Append-only:** No updates, no deletes, no locks inside `Engine`.

### 3.4 Group Scope (`Config_DealerMap`)
- `setGroupDealers(groupId, dealers)` deduplicates dealer IDs into:
  - `groupDealersVec_[groupId]` (iterated when collecting posting lists for `UserRole::Group`).
  - `groupDealersSet_[groupId]` (O(1) lookup in `allowRole()` if candidate selection switches to a smaller filter posting list).

---

## 4. Detailed Read Path (`Engine::queryTrades`)

### Step 1: Limit & Order Normalization
- `limit = (q.limit < 1) ? 100 : q.limit;` *(Note: `query_service.hpp` comment says "clamped to >= 1", but implementation resets `< 1` to `100`.)*
- `take = limit + 1` (the extra sentinel row detects `hasMore` without a second query).
- `normalizeOrderBy()`:
  - Empty `orderBy` → `(DateTime DESC, InId DESC)`.
  - Non-empty without `InId` → appends `InId` with **`orderBy.front().dir`**.
- `maybeFlipOrder()`: when `backward == true`, inverts `Asc ↔ Desc` on every `SortKey` in `effectiveOrder`.

### Step 2: Filter & Cursor Compilation
- `compileFilters()`:
  - Lowercases string filter literals once.
  - Builds `std::unordered_set<int64_t>` for numeric `FilterOp::In` when `inI64.size() > 8` (linear scan for `≤ 8`).
- `useCursor = q.hasCursor && q.seekCursor.size() == displayOrder.size()`.
- `compileCursor()`: for non-NULL string cursor fields, prefers lowercased `CursorValue::str` if non-empty, else `pool_.getLower(StrId(i64))`.

### Step 3: Candidate Selection (`CandMode`)
- Role scope initializes:
  - `Admin` / `SuperAdmin` / other → `CandMode::All` (`rows_`).
  - `Broker` → `SingleList` (`byBroker_[userCode]`) or `Empty`.
  - `Dealer` → `SingleList` (`byDealer_[userCode]`) or `Empty`.
  - `Group` → `MultiList` (≥ 2 non-empty dealer lists), `SingleList` (1 non-empty dealer list), or `Empty`.
- Equality filter switch: scans `q.filters` for `FilterOp::Eq` on `UserId`, `AccountCode`, `Exchange`, or `ScripCode`.
  - Any missing key → immediate `CandMode::Empty`.
  - Strictly smaller list than `estCandidates` → switches to `SingleList` on that list and sets `roleCheck = true` for `Broker`/`Dealer`/`Group`.
- Empty candidate exit flags:
  - `backward == true` → `hasPreviousPage = false`, `hasNextPage = true`.
  - `backward == false` → `hasNextPage = false`, `hasPreviousPage = q.hasCursor`.
  - `totalRecords = 0`.

### Step 4: Execution (Fast Path vs General Path)

**Fast path** runs when **all 5** hold:
1. `dateTimeMonotonic_ == true`
2. `compiledFilters.empty()`
3. `!roleCheck`
4. `candMode == All || candMode == SingleList` (multi-dealer `Group` takes general path)
5. `effectiveOrder` is `(DateTime DESC, InId DESC)` or `(DateTime ASC, InId ASC)`

Behavior:
- `totalRecords = n` in **O(1)**.
- Scans backward (`k = n - 1 .. 0`) for DESC or forward (`k = 0 .. n - 1`) for ASC.
- Skips rows `<= cursor` and stops as soon as `limit + 1` rows are collected.
- **Known bottleneck:** With a cursor far from the scan start (especially `BACKWARD` near the newest page), this linear scan becomes **O(N)** — measured at **7.62 ms/page** vs **3.51 µs/page** forward on 1M rows. Binary searching `(dateTime, inId)` fixes this to **O(log N)**.

**General path** (everything else):
- Single pass over `All`, `SingleList`, or all `multiLists`.
- Enforces `roleCheck` and `matchesAllFilters()` (SQL NULL rule: only `IsNull`/`IsNotNull` match NULL).
- Increments `totalRecords` **before** applying `seekCursor`.
- Maintains top `limit + 1` rows after cursor in a bounded heap (`std::make_heap` / `pop_heap` / `push_heap`), sorted at the end: **O(N log limit)**.
- SQL NULL ordering: `NULL` is strictly smaller than any non-NULL value (first in `ASC`, last in `DESC`).

### Step 5: Trim, Flip, Cursors & Hydration
- `hasMore = (picked.size() > limit)`; trims the `(limit + 1)`-th sentinel.
- `backward == true`: reverses `picked` back to display order; `hasPreviousPage = hasMore`, `hasNextPage = true` (per `GetAllTrades_V3`).
- `backward == false`: `hasNextPage = hasMore`, `hasPreviousPage = q.hasCursor`.
- Emits `startCursor` / `endCursor` from `picked.front()` / `picked.back()` in `displayOrder`.
- Returns **only `uint32_t` row indices** (`TradePage::rowIndices`); the API layer hydrates strings and fields only for the returned page (`limit` rows, typically 25–100).

---

## 5. SPSC Ring Buffer & Pure-C++ ODBC Poller

### 5.1 `SpscRingBuffer<T, Capacity>`
- Fixed power-of-two slot array allocated once at construction (`buffer_(Capacity)`).
- `writeIdx_` and `readIdx_` are separated onto distinct 64-byte cache lines (`alignas(64)`).
- Each side caches the peer's index (`cachedRead_`, `cachedWrite_`) and only executes an `acquire` load when the cached snapshot appears full/empty — eliminating cross-core cache-line bouncing on steady traffic.
- `release` store publishes the written slot (producer) or freed slot (consumer) with zero mutexes or syscalls.
- One slot distinguishes full from empty (`capacity() == Capacity - 1`).

### 5.2 `SqlTradePoller` (Windows ODBC, Pooled TCP)
- Enables process-wide pooling **once** before allocating `SQLHENV`:
  - `SQL_ATTR_CONNECTION_POOLING = SQL_CP_ONE_PER_HENV`
  - `SQL_ATTR_CP_MATCH = SQL_CP_RELAXED_MATCH`
- Opens 1 persistent TCP/ODBC connection and prepares `WHERE inID > ? ORDER BY inID ASC` once.
- Uses column-wise array fetch (`SQL_ATTR_ROW_BIND_TYPE = SQL_BIND_BY_COLUMN`, `SQL_ATTR_ROW_ARRAY_SIZE = cfg.batchSize`, default `256`) with `SQLLEN` NULL indicators for all 25 columns.
- Maps real Fitmind string-typed columns (`UserID`, `AccountCode`, `ScripCode`, `Exchange`, `GroupCode`) to compact integer IDs via `CodeMapper` (with reverse `name(id)` lookup for display).
- Parses `numeric(20,6)` prices via `SQL_C_CHAR` → exact `Px4` (no float precision loss).
- `safetyOverlap` optionally re-reads `[lastInId - overlap, ...]`; `Engine::onTrade()` drops any duplicates cleanly.
- `runLoop()` reconnects with exponential backoff (`200 ms` up to `cfg.maxReconnectMs`) on poll/link failures.

---

## 6. Verified Benchmarks & Real Fitmind Findings

Measured on **Windows x64 MSVC (C++14 `/O2`)** against real data from `fitmind.connectcloud365.com:60381` (`Friskit.dbo.tbTradeBook`: 150 rows, `Config_DealerMap`: 178 rows / 1 group `HO` / 101 non-empty dealers).

### 6.1 SPSC & Engine Throughput
| Scenario | Throughput | Avg / Latency | Notes |
|---|---:|---|---|
| Pre-interned `TradeRow` (1M rows, cap 65,536, unthrottled) | **3.26 M/s** | 306.5 ns avg · `onTrade` **p50 200 ns**, p99 900 ns | RAM delta **193.96 MB** (**203.38 B/trade**); saturated ring e2e `p50 20.0 ms` is queue wait |
| Pre-interned spike (100k rows, cap 65,536, unthrottled) | **4.55 M/s** | `onTrade` **p50 100 ns**, p99 600 ns | `fullSpins=75,880` |
| Raw `TradeWireMsg` (250k rows, consumer interns) | **1.99 M/s** | 503.8 ns avg · `onTrade+intern` **p50 300 ns**, p99 1.3 µs | Pre-interning is **~1.64× faster** even with 17 unique strings |
| Paced live burst (100k @ **100k/s**, `fullSpins=0`) | 100k/s | Uncongested SPSC e2e **p50 400 ns** (min 200 ns) | Windows desktop scheduler jitter drives tail (p95 183.9 µs, p99 2.49 ms) |
| Sequential drain read (1M rows) | **179.2 M/s** | **5.58 ms** total (5.58 ns/row) | Ideal for async cold writer |

### 6.2 Query Latency (1M Real-Shaped Rows, `limit=100`)
| Query | Latency | Note |
|---|---:|---|
| Default page 1 (`Admin` / `Broker` / `Dealer`) | **0.53–0.64 µs** | Fast path (`O(1)` count) |
| Keyset 10 `FWD` pages (from top) | **3.51 µs/page** | Fast path scan near end |
| Keyset 10 `BWD` pages (from page 10) | **7.62 ms/page** | **Known O(N) bottleneck** (linear scan from index 0) |
| Custom sort (`TradePrice DESC`) | **10.92 ms/query** | Full-table bounded heap |
| Filtered (`OPTFUT & Buy`) | **45.61 ms/query** | Full scan (all 1M rows share 1 `Exchange` & 1 `UserID`) |
| Filtered (`ScripDesc CONTAINS 'gold'`) | **59.80 ms/query** | Full scan + substring search |

### 6.3 ODBC Pooled TCP Latency (Remote Fitmind Server)
| Operation | Latency |
|---|---:|
| Cold TCP/ODBC handshake | **732 – 1,438 ms** *(note: server intermittently drops ~50% of cold SYNs; CLI retries)* |
| Pooled disconnect + reconnect | **5.52 ms** (**~150× faster** than cold handshake) |
| `Config_DealerMap` load | **7.58 – 29.38 ms** |
| Initial snapshot (150 rows) | **25.24 – 94.85 ms** |
| Incremental delta poll (0 rows) | **10.77 – 34.41 ms** |

### 6.4 Real Fitmind SQL vs Engine Schema Mismatches
| Column(s) | Real SQL Server (`dbo.tbTradeBook`) | Current C++ `Engine` |
|---|---|---|
| `UserID`, `AccountCode`, `ScripCode`, `Exchange`, `GroupCode` | `nvarchar` / `varchar` (`'CNTRL-EX'`, `'BFJ047'`, `''`, `'MCX'`, `'HO'`) | `uint32_t` / `uint16_t` (mapped in `SqlTradePoller::CodeMapper`) |
| `SQLDateTime`, `DateTime` | `nvarchar(80)` (`'20261215-00:00:00'`) | `int64_t` ticks |
| `ExpiryDate` | `nvarchar(80)` (`'05Feb2027'`) | `int32_t` (`YYYYMMDD`) |
| `StrikePrice`, `TradePrice` | `numeric(20, 6)` (futures use `-0.010000`) | `Px4` (`int64_t`, × 10⁴; all 150 current rows fit cleanly) |
| `OptType` | `'CE'`, `'PE'`, `'XX'` | `OptType` enum (`None=0`, `CE=1`, `PE=2`) |
| `BuySellFlag` | `'Buy'`, `'Sell'` | `uint8_t` (`0=Sell`, `1=Buy`) |
| `MainTradeID`, `CustomID` | `int` (`CustomID` nullable) | `StrId` (formatted as string in `SqlTradePoller`) |

---

## 7. Eviction Policy & Caching Reality Check

### 7.1 Do You Cache All `TradeQuery` Rows?
**No — there are two completely different things here:**
1. **Query / page result caching (`TradeQuery` → `TradePage`):**
   - `Engine` does **not** cache query results at all. Every `queryTrades()` call runs on demand and returns only `limit` (`uint32_t`) row indices. Do **not** cache every arbitrary filter/cursor combination inside `Engine`.
2. **Hot trade blotter rows (`rows_`):**
   - **Yes — today, `Engine` keeps EVERY ingested trade row in RAM forever.**
   - **There is currently NO eviction policy implemented.** `rows_`, `rowByInId_`, `byDealer_`, `byBroker_`, `byExch_`, `byScrip_`, and `pool_` all grow monotonically until the process restarts or runs out of RAM.

### 7.2 Realistic Production RAM Math
| Workload | Bytes / Trade | 1M Trades | 5M Trades | 10M Trades | 50M Trades |
|---|---:|---:|---:|---:|---:|
| Repeating strings (verified bench) | ~203 B | ~203 MB | ~1.0 GB | ~2.0 GB | ~10 GB |
| Unique `TradeNum`/`OrderNum` in global `StringPool` *(est.)* | ~350–500 B | ~350–500 MB | ~1.8–2.5 GB | ~3.5–5.0 GB | ~17–25 GB |

*(Unique high-cardinality strings double-store exact + lowercased copies plus an `unordered_map` node — that is usually the #1 memory hog in a real day's blotter, bigger than `TradeRow` itself!)*

### 7.3 Recommended Eviction Policy (3 Options)

#### Option A — Daily Session Reset (**Recommended First** for NSE/BSE/MCX)
- Hold **today's trading session only** in `Engine` (e.g., 1M–5M rows easily fits in 0.5–2.5 GB RAM).
- After EOD close and confirmed cold persistence:
  1. Drain all remaining rows to the cold store and confirm `persistedInId == maxInId`.
  2. Reset / swap to a brand-new `Engine` for the next trading day (frees `rows_`, `rowByInId_`, posting lists, `StringPool`, and `CodeMapper` in one shot with zero fragmentation).
- Anything older than today goes straight to the cold store.

#### Option B — Segmented Ring Eviction (For 24×7 or Hard RAM Caps)
- **Never** do per-row `rows_.erase(...)` — shifting `rows_` invalidates every `uint32_t rowIdx` inside all posting lists and `rowByInId_`.
- Instead, split `rows_` into fixed-size **sealed segments** (e.g., `256k` or `512k` rows each):
  - Each `Segment` owns its own `rows`, posting lists, `minDateTime`/`maxDateTime`, `minInId`/`maxInId`, and **segment-local `StringPool`** (so dropping a segment actually frees string memory!).
  - When RAM exceeds high-watermark (or segment age > retention TTL, e.g., 6 hours):
    - **Evict only if `segment.maxInId <= coldPersistedInId`** (never drop unpersisted trades).
    - Drop the whole oldest `Segment` in **O(1)**.
  - Keep a `maxEvictedInId` watermark (plus a small bloom filter / ring if out-of-order replays exist) so old duplicate replays are rejected instead of re-inserted.

#### Option C — Keep High-Cardinality Strings Out of `StringPool`
- `TradeNum`, `OrderNum`, `MainTradeId`, `CustomId` are rarely filtered with `Contains` across millions of rows and are almost always unique.
- Store them in fixed inline char arrays (or a per-segment arena / cold lookup) and reserve `StringPool` for low-cardinality repeating columns (`ScripDesc`, `SecurityType`, `RefText`, `MemberCode`, `TerminalId`, `AlgoId`, `CtclId`).

---

## 8. Cold Path Blueprint (What Needs to Be Built)

Everything below is **NOT built yet** and defines the production cold-path checklist:

### 8.1 Async Cold Writer (`Engine` → Cold Store)
- Run a **dedicated cold-writer thread** completely off the hot path.
- Track `size_t flushedIdx = 0` and atomic `int64_t persistedInId = 0`.
- Every `250–1000 ms` (or when `engine.size() - flushedIdx >= 5000`):
  - Read contiguous rows `[flushedIdx .. snapshotSize)` (sequential read was measured at **179.2 M rows/s**).
  - Batch-insert to cold storage:
    - **SQL Server:** ODBC Bulk Copy (`bcp_init` / `bcp_sendrow` / `bcp_batch`) or Table-Valued Parameter (TVP) — **not** row-by-row `INSERT`.
    - **OLAP / Multi-Month Archive (recommended at scale):** **ClickHouse** or **Parquet** partitioned by `TradeDate`.
  - Only **after** the batch commits, advance `flushedIdx` and `persistedInId` (this watermark gates both crash recovery and eviction).

### 8.2 Crash Recovery & Seamless Live Handoff
1. Start `Engine` empty; load `Config_DealerMap` over pooled TCP/ODBC.
2. Replay current session rows (`WHERE TradeDate = today`) from the cold store into `Engine` (preserve `(dateTime, inId)` order to keep `dateTimeMonotonic_ == true`).
3. Start buffering live trades in the SPSC ring during replay.
4. Drain live ring into `Engine` — `inId` dedup automatically discards any overlap between snapshot and live stream.

### 8.3 Unified Hot + Cold Query Router (API Layer)
```text
GET /report/get-all-trades/v3
  ├─ Query strictly inside hot window (dateTime >= hotMinDateTime)?
  │    └─► Engine::queryTrades()   (µs – few ms)
  ├─ Query asks for older dates / archived days?
  │    └─► Cold Store ([Friskit].[GetAllTrades_V3] or ClickHouse)
  └─ Query spans boundary (user pages past oldest hot row)?
       ├─► Hot returns remaining rows; API marks hasNextPage = true if cold has rows < hotMinDateTime
       └─► Next cursor seeks directly into Cold Store with same orderBy + seekCursor
```
- **Optional API-level cache only:** If the UI hammers identical heavy admin/historical filter queries, put a **short-TTL LRU cache (e.g. 2–5 s, keyed by `(role, userCode, filters, sort, cursor)`)** in the **API layer** — never inside `Engine`.
- **`TotalRecords` across hot + cold:** For intraday queries, `Engine` is exact. For multi-day combined views, sum `coldTotal + hotTotal` (caching `coldTotal` aggressively since historical days are immutable).

### 8.4 Reader/Writer Concurrency Safety (CRITICAL Before Production!)
Right now `Engine` has **zero locks**. Calling `queryTrades()` from an HTTP thread while the writer thread calls `onTrade()` is **undefined behavior / crash** because `std::vector::push_back`, `StringPool::intern`, and `unordered_map` inserts reallocate!

Choose one model before exposing concurrent readers:
1. **Single-threaded mux:** Drain SPSC batch → run queued queries on the **same thread** (simplest, zero locks, works well if query QPS is moderate).
2. **RWLock / `shared_mutex` around batches:** Writer commits batches under exclusive lock (e.g. every 1–5 ms); readers hold shared lock. Simple and safe, small read pauses on heavy batches.
3. **Chunked lock-free append (best for ultra-low-latency):** Fixed-size non-reallocating chunks + atomic `publishedCount` + immutable per-chunk strings + copy-on-write/atomic posting-list blocks so readers never block writers and never see reallocations.

---

## 9. Prioritized Engineering Backlog

| Priority | Item | Why It Matters |
|---|---|---|
| **P0** | **Reader/writer synchronization** (Section 8.4) | Prevents UB/crashes under concurrent HTTP queries + live ingestion |
| **P0** | **Binary search in `query_service.cpp` fast path** | Fixes `BACKWARD` keyset paging from **7.62 ms/page → ~3 µs/page** (`O(log N)`) |
| **P1** | **EOD session reset or segmented eviction + `persistedInId` gate** | Bounds RAM safely instead of growing forever |
| **P1** | **Async cold writer (bulk insert / ClickHouse)** | Guarantees durability and enables crash recovery + eviction |
| **P1** | **Fix `StringPool` growth for unique IDs** | Prevents `TradeNum`/`OrderNum` from dominating RAM in production |
| **P1** | **Schema alignment with real Fitmind SQL** | Native handling of string codes, `numeric(20,6)` prices, `OptType='XX'`, `int` `MainTradeID`/`CustomID` |
| **P2** | **Secondary indexes / bitsets** (`SecurityType`, `BuySellFlag`, `OptType`, `ExpiryDate`) | Cuts non-indexed 1M-row filtered queries from **45–60 ms** down to sub-ms/few-ms |
| **P2** | **Align `TradeQuery::limit` doc vs code** | `query_service.hpp` says "clamped to >= 1"; `query_service.cpp` resets `< 1` to `100` |
| **P2** | **Live OMS / Feed Handler producer swap** | Replace ODBC polling with SHM SPSC, TCP SBE, or Aeron/UDP multicast + TCP gap recovery |
| **P2** | **Linux port** | POSIX sockets / `recvmmsg` / `SO_BUSY_POLL` / `mmap` SHM SPSC and deterministic CPU core pinning |

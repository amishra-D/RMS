# RMS LiveTrades Engine — Architecture & Operations Guide

A single-writer, append-only, zero-lock C++14 trade blotter engine replacing SQL Server's `[Friskit].[GetAllTrades_V3]` read path (`GET /report/get-all-trades/v3`).

For the SQL source tables, 25-column `FieldId`/`nullMask` schema, parameter mapping, and parity edge cases, see [SOURCE_TABLES.md](./SOURCE_TABLES.md).
For the full walkthrough including `ingest/` (SPSC ring + pooled ODBC poller), verified Fitmind benchmarks, eviction policy, and cold-path blueprint, see [ENGINE_DEEP_DIVE.md](./ENGINE_DEEP_DIVE.md).

---

## 1. End-to-End Dataflow

```mermaid
flowchart LR
    subgraph Sources["Upstream Sources"]
        TB["tbTradeBook\n(replay + live trades)"]
        CD["Config_DealerMap\n(GroupCode -> DealerCodes)"]
    end

    subgraph Engine["Single-Writer Core (rms::trades::Engine)"]
        DD["Idempotency Guard\nmaxInId_ + rowByInId_\n+ dateTimeMonotonic_"]
        SP["StringPool\n(exact + lowercased copies,\nStrId 0 = empty/NULL)"]
        RS["Contiguous Row Store\nrows_ (vector of TradeRow)"]
        IDX["Secondary Posting Lists\nbyDealer_ / byBroker_\nbyExch_ / byScrip_"]
        GRP["Group Scope Maps\ngroupDealersVec_\ngroupDealersSet_"]
    end

    subgraph Read["Read Path (queryTrades)"]
        PLAN["Candidate Selection\n(role scope vs smallest\nEq filter posting list)"]
        FAST["Fast Path\nO(1) count + early-stop scan\n(monotonic default sort)"]
        GEN["General Path\nsingle pass + bounded heap\nO(N log limit)"]
        OUT["TradePage\nrowIndices + cursors +\nflags + totalRecords"]
    end

    TB --> DD
    DD -->|new TradeInput| SP --> RS
    DD -->|new TradeRow| RS
    RS --> IDX
    CD --> GRP
    GRP & IDX & RS & SP --> PLAN
    PLAN -->|eligible| FAST --> OUT
    PLAN -->|fallback| GEN --> OUT
```

---

## 2. Module Layout

| File | Responsibility | Hot Path? |
|---|---|---|
| `types/types.hpp` | Interned ID aliases (`StrId`, `DealerId`, `BrokerId`, `GroupId`, `ScripId`, `ExchId`), fixed-point `Px4`, enums (`UserRole`, `OptType`, `FieldId`, `FilterOp`, `SortDir`), `nullBit()`, `isStringField()`, query structs (`FilterPred`, `SortKey`, `CursorValue`), and `IntHash64` (SplitMix64 hasher). | Yes (inline) |
| `rows/string_pool.hpp` | `StringPool` interner storing exact display strings and pre-lowercased ASCII copies in parallel vectors. ID `0` (`kEmptyStrId`) is permanently reserved for `""`. | Ingest + Read |
| `rows/rows.hpp` | Compact 25-column `TradeRow` (fixed-size, `StrId`-indexed strings, `Px4` prices, 32-bit `nullMask`), `TradeInput` (ergonomic ingress struct with `std::string` fields), `isFieldNull()`, `setFieldNull()`, and `getFieldI64()`. | Yes (data layout) |
| `engine/query_service.hpp` | Public read contracts: `TradeQuery` and `TradePage`. | Contract |
| `engine/engine.hpp` | `EngineStats` and `Engine` class interface / owned storage containers. | Core API |
| `engine/engine.cpp` | Warmup (`setGroupDealers`, `reserve`), write path (`onTrade` overloads with dedup and monotonicity tracking), and `allowRole()`. | **Write core** |
| `engine/query_service.cpp` | `Engine::queryTrades()`: filter/cursor compilation, candidate list selection, fast path, bounded-heap general path, `BACKWARD` reversal, and cursor/flag construction. | **Read core** |
| `CMakeLists.txt` | Builds static library `rms_live_trades` plus `reconcile_test` and `bench_engine` targets (C++14, `-Wall -Wextra -Wpedantic -O2` / `/W4 /O2`). | Build |

---

## 3. Core Mechanics

### 3.1 Compact Row Store & String Interning
- All rows live contiguously in `rows_` (`std::vector<TradeRow>`), making sequential scans (export, replay, fast-path paging) cache-friendly.
- Variable-length string columns (11 of the 25 columns) are interned in `StringPool` and stored as 32-bit `StrId` values inside `TradeRow`.
- `StringPool::intern()` deduplicates by exact string equality (`std::unordered_map<std::string, StrId>`) and stores an ASCII-lowercased mirror in `lower_` once at ingest so filtering and sorting avoid per-row lowercasing.
- Prices (`StrikePrice`, `TradePrice`) use `Px4` (`int64_t`, scaled × 10⁴) for exact integer comparison with zero floating-point drift.
- SQL NULL state is stored in a single 32-bit `nullMask`, with bit `i` matching `static_cast<uint8_t>(FieldId::...)`.

### 3.2 Write Path & Idempotency (`onTrade`)
- `onTrade(const TradeInput&)` checks for duplicate `inId` **before** interning any strings into `StringPool`, avoiding wasted allocations on replays.
- Duplicate detection uses a fast monotonic guard (`hasAnyRow_ && inId <= maxInId_`) followed by a `rowByInId_` hash-map lookup for out-of-order replays. Duplicates increment `stats_.duplicateTrades` and return `false`.
- `dateTimeMonotonic_` starts `true` and permanently flips to `false` if:
  - the first row has `FieldId::DateTime` marked NULL in `nullMask`, or
  - a subsequent row has `dateTime < lastDateTime_`, `(dateTime == lastDateTime_ && inId < maxInId_)`, or `FieldId::DateTime` marked NULL (also increments `stats_.outOfOrderDates`).
- Each accepted row appends its index `idx` to `rows_`, inserts `(inId, idx)` into `rowByInId_`, and appends `idx` to all four secondary posting lists (`byDealer_`, `byBroker_`, `byExch_`, `byScrip_`).
- `Engine` is strictly append-only; it does not mutate or delete previously ingested rows.

### 3.3 Group Scoping (`Config_DealerMap`)
- `setGroupDealers(groupId, dealers)` deduplicates dealer IDs into:
  - `groupDealersVec_[groupId]` — dense vector iterated when collecting posting lists for `UserRole::Group`.
  - `groupDealersSet_[groupId]` — hash set used for O(1) membership checks in `allowRole()` when candidate selection switches to a smaller filter posting list.

### 3.4 Query Execution (`queryTrades`)
1. **Order normalization & direction flip**
   - Empty `orderBy` defaults to `(DateTime DESC, InId DESC)`.
   - Non-empty `orderBy` without `InId` automatically appends `InId` using `orderBy.front().dir` as tiebreaker.
   - When `backward == true`, every `SortKey` direction is inverted in `effectiveOrder`; the resulting page is reversed back to `displayOrder` before returning.
2. **Filter & cursor compilation**
   - String filter literals are lowercased once; numeric `FilterOp::In` builds an `std::unordered_set<int64_t>` when `inI64.size() > 8` (linear scan otherwise).
   - `seekCursor` is used only when `hasCursor == true` and `seekCursor.size() == displayOrder.size()`.
   - For non-NULL string cursor values, `src.str` (lowercased) is preferred when non-empty; otherwise `pool_.getLower(StrId(src.i64))` is used.
3. **Candidate selection (`CandMode`)**
   - Role scope selects `All` (`Admin`/`SuperAdmin`/other), `SingleList` (`Broker` via `byBroker_`, `Dealer` via `byDealer_`, or `Group` with 1 non-empty dealer list), `MultiList` (`Group` with ≥ 2 non-empty dealer lists), or `Empty`.
   - Any `FilterOp::Eq` filter on `UserId`, `AccountCode`, `Exchange`, or `ScripCode` is checked against its posting list:
     - Missing key → immediate `CandMode::Empty` exit.
     - Strictly smaller list than `estCandidates` → switches to `SingleList` pointing to that filter list, setting `roleCheck = true` for `Broker`, `Dealer`, and `Group`.
4. **Fast path** — runs when all of the following hold:
   - `dateTimeMonotonic_ == true`
   - no filters (`compiledFilters.empty()`)
   - `!roleCheck`
   - `CandMode::All` or `CandMode::SingleList` (note: a `Group` spanning ≥ 2 dealers takes the general path)
   - `effectiveOrder` is `(DateTime DESC, InId DESC)` or `(DateTime ASC, InId ASC)`
   - Computes `totalRecords` in O(1), scans from the end (DESC) or start (ASC), skips rows at or before `seekCursor`, and stops once `limit + 1` rows are collected.
5. **General path** — single pass over `All`, `SingleList`, or all `multiLists`:
   - Enforces `roleCheck` (if active) and `compiledFilters`.
   - Increments `totalRecords` **before** the cursor seek comparison (matching `GetAllTrades_V3`).
   - Maintains the top `limit + 1` rows after the cursor in a bounded heap (`std::make_heap` / `pop_heap` / `push_heap`), then sorts the final `<= limit + 1` rows: `O(N log limit)`.
6. **Sentinel trim, flags & cursors**
   - Trims the `(limit + 1)`-th sentinel row to compute `hasMore`.
   - Reverses `picked` for `backward == true`.
   - Populates `startCursor` / `endCursor` from `picked.front()` / `picked.back()` in `displayOrder` when non-empty.
   - Returns row indices (`TradePage::rowIndices`); the API/serializer layer hydrates only the current page's fields and strings via `row(idx)` and `resolveString(id)`.

---

## 4. Threading & Operational Notes

- **Single-writer model:** `Engine` has no internal mutexes. Run ingestion (`onTrade`, `setGroupDealers`, `internString`) on a single writer thread/core, and synchronize read access externally (or snapshot/drain) if serving concurrent HTTP/WebSocket queries.
- **Warmup sequence:**
  1. Call `reserve(expectedRows)` to avoid reallocating `rows_` and `rowByInId_` during replay.
  2. Load `Config_DealerMap` via `setGroupDealers(groupId, dealers)`.
  3. Replay `tbTradeBook` (ordered by `(dateTime, inId)` whenever possible to preserve `dateTimeMonotonic_`) via `onTrade()`.
  4. Attach live trade ingestion.
- **Observability:** Check `size()`, `stats()` (`appliedTrades`, `duplicateTrades`, `outOfOrderDates`), and `isDateTimeMonotonic()` to monitor replay health and verify whether the fast path remains active.
- **Pre-interning fast ingest:** For high-volume replay or benchmarking where strings repeat, call `internString()` ahead of time and feed `onTrade(const TradeRow&)` instead of `onTrade(const TradeInput&)`.

---

## 5. Build, Test & Benchmark

> **Note:** `.gitignore` excludes `**/tests/`, `build/`, and compiled binaries (`*.exe`, `*.obj`, `*.o`, `*.pdb`, `*.ilk`). The `reconcile_test` and `bench_engine` CMake targets require local `tests/reconcile_test.cpp` and `tests/bench_engine.cpp` files in `core/LiveTrades/tests/`.

With CMake (from `core/LiveTrades`):
```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
.\build\bench_engine.exe
```

Direct `g++` (MinGW, from `core/LiveTrades`):
```powershell
g++ -std=c++14 -O2 -Wall -Wextra -Wpedantic engine\engine.cpp engine\query_service.cpp tests\reconcile_test.cpp -o tests\reconcile_test.exe
.\tests\reconcile_test.exe

g++ -std=c++14 -O2 -Wall -Wextra -Wpedantic engine\engine.cpp engine\query_service.cpp tests\bench_engine.cpp -o tests\bench_engine.exe
.\tests\bench_engine.exe
```

`bench_engine` accepts an optional trade count argument (defaults to `2000000`) and reports `sizeof(TradeRow)`, ingest throughput (`ms`, `ns/trade`, `M trades/s`), process RAM delta/RSS/peak (Windows `GetProcessMemoryInfo`), query latencies (default Admin/Dealer/Group, 10 FWD + 10 BWD keyset pages, filtered query, custom full-table sort), and sequential drain read throughput.

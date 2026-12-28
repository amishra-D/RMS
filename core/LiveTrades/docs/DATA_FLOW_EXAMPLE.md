# LiveTrades Engine — End-to-End Data Flow Walkthrough (Real Fitmind Example)

Traces **one real row (`inID = 163`)** from `Friskit.dbo.tbTradeBook` on SQL Server all the way through ODBC polling, `TradeEvent`, `SPSCRingBuffer`, `Engine`, `queryTrades()`, cursor pagination, and response hydration.

---

## 0. First: Why Does `sql_poller_test.exe` Always Reconnect to SQL?

`sql_poller_test.exe` is a **one-shot CLI process**:
1. Starts with an **empty** in-memory `Engine`.
2. Connects to SQL Server over pooled TCP/ODBC, loads `Config_DealerMap` + all rows from `tbTradeBook` into RAM (`rows_`).
3. Runs your query in **microseconds** purely from RAM (zero extra SQL queries).
4. Prints the output and **exits** — the OS reclaims all RAM, so the next terminal invocation starts empty again.

**In a long-running server/daemon (production):**
```text
Process starts (ONCE):
  SQL Server ──► Connect + load Config_DealerMap + snapshot into Engine (RAM)

While running (24/7 or trading day):
  Background poller / Aeron feed ──► appends ONLY new trades into Engine (RAM)
  HTTP Query #1      ──► hits RAM only (0.5–25 µs, ZERO SQL calls)
  HTTP Query #2      ──► hits RAM only (0.5–25 µs, ZERO SQL calls)
  HTTP Query #10,000 ──► hits RAM only (0.5–25 µs, ZERO SQL calls)
```

> **Note on "caching":** `Engine` keeps the **trade rows (`rows_`)** in RAM for the life of the process (that's the hot store). Individual query results (`TradePage`) are **not** cached — they are computed on demand from `rows_` in microseconds.

---

## 1. Full Pipeline Overview

```mermaid
flowchart TD
    S0["Stage 0: SQL Server (Friskit.dbo.tbTradeBook)\nRaw nvarchar + numeric(20,6) + int row"]
    S1["Stage 1: SqlTradePoller (Producer Thread, Core 0)\nPooled TCP/ODBC, prepared WHERE inID > ?, batch=256"]
    S2["Stage 2: TradeEvent (480 B POD, rows/events.hpp)\nRaw SQL codes, Px6 prices, zero heap allocs"]
    S3["Stage 3: SPSCRingBuffer<TradeEvent, 65536>\ntry_push_bulk (release) -> try_pop_bulk (acquire)"]
    S4["Stage 4: tradeEventToInput() (Consumer Thread, Core 2)\nCodeMapper (strings -> IDs), px6ToPx4(), TradeInput"]
    S5["Stage 5: Engine::onTrade()\nDedup -> StringPool::intern -> TradeRow (120 B)\n-> rows_ + rowByInId_ + 4 posting lists"]
    S6["Stage 6: Engine::queryTrades(TradeQuery)\nCandidate list -> filter -> count -> heap -> cursor"]
    S7["Stage 7: Hydration (API / CLI Layer)\nResolve rowIndices -> strings & code names"]

    S0 --> S1 --> S2 --> S3 --> S4 --> S5 --> S6 --> S7
```

---

## 2. Stage 0 — Raw Row in SQL Server (`Friskit.dbo.tbTradeBook`)

Actual row pulled from Fitmind (`inID = 163`):

| Column | SQL Type | Raw SQL Value |
|---|---|---|
| `inID` | `int` | `163` |
| `SQLDateTime` | `nvarchar(80)` | `'20261215-00:00:00'` |
| `DateTime` | `nvarchar(80)` | `'20261215-00:00:00'` |
| `TradeNum` | `nvarchar(80)` | `''` |
| `OrderNum` | `nvarchar(80)` | `''` |
| `UserID` | `nvarchar(20)` | `'CNTRL-EX'` |
| `TerminalID` | `nvarchar(20)` | `''` |
| `CTCLID` | `nvarchar(20)` | `'1'` |
| `AlgoID` | `nvarchar(20)` | `''` |
| `AccountCode` | `nvarchar(20)` | `'BFJ047'` |
| `MemberCode` | `nvarchar(20)` | `''` |
| `ScripCode` | `nvarchar(20)` | `''` |
| `Exchange` | `nvarchar(20)` | `'MCX'` |
| `OptType` | `nvarchar(2)` | `'PE'` |
| `ExpiryDate` | `nvarchar(80)` | `'31Dec2026'` |
| `StrikePrice` | `numeric(20,6)` | `130000.000000` |
| `ScripDescription` | `nvarchar(80)` | `'GOLD'` |
| `BuySellFlag` | `nvarchar(4)` | `'Buy'` |
| `TradeQty` | `int` | `10` |
| `TradePrice` | `numeric(20,6)` | `4531.500000` |
| `MainTradeID` | `int` | `0` |
| `SecurityType` | `nvarchar(20)` | `'OPTFUT'` |
| `ReferenceText` | `nvarchar(50)` | `'OpenPos'` |
| `PendingQty` | `int` | `0` |
| `CustomID` | `int` (nullable) | `0` |

---

## 3. Stage 1 — `SqlTradePoller` (Producer Thread, Core 0)

File: [ingest/sql_poller.cpp](../ingest/sql_poller.cpp)

1. Opens (or reuses from ODBC pool) **1 persistent TCP connection** (`SQL_CP_ONE_PER_HENV`).
2. Executes the single **prepared statement** with `paramInId = lastInId`:
   ```sql
   SELECT inID, SQLDateTime, DateTime, ... FROM dbo.tbTradeBook
   WHERE inID > ? ORDER BY inID ASC
   ```
3. Fetches up to `batchSize = 256` rows per `SQLFetch()` using column-wise arrays (`SQL_BIND_BY_COLUMN`).
   - Checks `ind[col][i] == SQL_NULL_DATA` → sets bit `col` in `ev.nullMask`.
4. Parses text/numeric fields into binary integers with **no floating-point math**:
   - `parseSqlDateTime("20261215-00:00:00")` → `20261215000000`
   - `parseExpiryDate("31Dec2026")` → `20261231`
   - `parsePx6("130000.000000")` → `130000000000` (`× 10⁶`)
   - `parsePx6("4531.500000")` → `4531500000` (`× 10⁶`)
   - `parseOptType("PE")` → `2` (`OptType::PE`)
   - `parseBuySell("Buy")` → `1`
5. Advances `lastInId` to the max `inID` seen (`300` after the 150-row snapshot), so the next poll fetches **only** `inID > 300`.
6. **Does NOT touch `CodeMapper`, `StringPool`, or `Engine`** — zero shared mutable state with the consumer thread.

---

## 4. Stage 2 — `TradeEvent` (`480 B` POD, zero heap allocations)

File: [rows/events.hpp](../rows/events.hpp)

Row `163` becomes this flat, trivially-copyable struct (reusable across SPSC **and** future Aeron IPC / UDP multicast):

```cpp
TradeEvent ev{
  .inId         = 163,
  .sqlDateTime  = 20261215000000,
  .dateTime     = 20261215000000,
  .strikePrice  = 130000000000,   // Px6 (130000.000000)
  .tradePrice   = 4531500000,     // Px6 (4531.500000)
  .enqueueNs    = 123456789000,   // QPC timestamp
  .expiryDate   = 20261231,       // YYYYMMDD
  .tradeQty     = 10,
  .pendingQty   = 0,
  .mainTradeId  = 0,
  .customId     = 0,
  .nullMask     = 0,              // no SQL NULLs in this row
  .optType      = 2,              // PE
  .buySellFlag  = 1,              // Buy
  .tradeNum     = "",
  .orderNum     = "",
  .userId       = "CNTRL-EX",     // raw SQL code
  .terminalId   = "",
  .ctclId       = "1",
  .algoId       = "",
  .accountCode  = "BFJ047",       // raw SQL code
  .memberCode   = "",
  .scripCode    = "",
  .exchange     = "MCX",          // raw SQL code
  .scripDesc    = "GOLD",
  .securityType = "OPTFUT",
  .refText      = "OpenPos",
};
```

---

## 5. Stage 3 — Lock-Free `SPSCRingBuffer<TradeEvent, 65536>`

File: [ring/spsc_ring.hpp](../ring/spsc_ring.hpp)

1. **Producer (Core 0)** calls `ring.try_push_bulk(batch.data(), batch.size())`:
   - Reads its local `producer_head_` and `cached_tail_` (refreshes `tail_` with `memory_order_acquire` only if ring looks full).
   - Copies `TradeEvent` structs into `buffer_[(head + i) & 65535]`.
   - Publishes `head_.store(head + write_count, memory_order_release)`.
2. **Consumer (Core 2)** calls `ring.try_pop_bulk(batch.data(), 64)`:
   - Refreshes `head_` with `memory_order_acquire` only when local cache says empty.
   - Copies up to 64 `TradeEvent`s out into its local vector.
   - Publishes `tail_.store(tail + read_count, memory_order_release)`.
   - Zero mutexes, zero syscalls — measured **200 ns p50** single-item hop and **16.31 M events/s (7.29 GiB/s)** bulk-64!

---

## 6. Stage 4 — `tradeEventToInput()` (Consumer Thread, Core 2)

File: [ingest/sql_poller.hpp](../ingest/sql_poller.hpp)

Converts the wire event into `Engine`'s `TradeInput` using **consumer-owned** `CodeMapper`s (no locks needed):

| Conversion | Before (`TradeEvent`) | After (`TradeInput`) |
|---|---|---|
| `dealers.getOrAdd("CNTRL-EX")` | `"CNTRL-EX"` | `userId = 102` *(ID 1..101 came from `Config_DealerMap`)* |
| `brokers.getOrAdd("BFJ047")` | `"BFJ047"` | `accountCode = 4` *(illustrative ID assigned on first sight)* |
| `exchanges.getOrAdd("MCX")` | `"MCX"` | `exchange = 1` |
| `scrips.getOrAdd("")` | `""` | `scripCode = 0` (`0` = empty/NULL) |
| `px6ToPx4(130000000000)` | `130000000000` (`Px6`) | `strikePrice = 1300000000` (`Px4`) |
| `px6ToPx4(4531500000)` | `4531500000` (`Px6`) | `tradePrice = 45315000` (`Px4`) |
| `std::to_string(0)` | `int32_t 0` | `mainTradeId = "0"`, `customId = "0"` |

---

## 7. Stage 5 — `Engine::onTrade()` (Single Writer, Core 2)

File: [engine/engine.cpp](../engine/engine.cpp)

1. **Fast duplicate check (before interning strings!):**
   - `hasAnyRow_` is `true`, `inId = 163`, `maxInId_ = 162`.
   - Since `163 > 162`, it skips the `rowByInId_` hash lookup completely and knows `163` is new.
   - *(If a replay ever sends `inID = 163` again, `163 <= maxInId_` hits `rowByInId_.find(163)` → increments `duplicateTrades` and returns `false` without interning any strings.)*
2. **String interning (`StringPool`):**
   - `""` → `StrId 0` (always reserved).
   - `"1"` → `StrId 1` (exact `"1"`, lower `"1"`).
   - `"GOLD"` → `StrId 2` (exact `"GOLD"`, lower `"gold"`).
   - `"OPTFUT"` → `StrId 3` (exact `"OPTFUT"`, lower `"optfut"`).
   - `"OpenPos"` → `StrId 4` (exact `"OpenPos"`, lower `"openpos"`).
   - `"0"` → `StrId 5` (exact `"0"`, lower `"0"`).
   - *(Already-seen strings just return their existing `StrId` in O(1).)*
3. **Build compact `TradeRow` (`120 B`, `4×` smaller than `TradeEvent`):**
   ```text
   rows_[idx = 12] = {
     inId=163, sqlDateTime=20261215000000, dateTime=20261215000000,
     userId=102, accountCode=4, exchange=1, scripCode=0,
     optType=2 (PE), buySellFlag=1 (Buy), expiryDate=20261231,
     strikePrice=1300000000 (Px4), tradePrice=45315000 (Px4),
     tradeQty=10, pendingQty=0,
     ctclId=1, scripDesc=2, securityType=3, refText=4,
     mainTradeId=5, customId=5, (remaining StrIds = 0), nullMask=0
   }
   ```
4. **Monotonicity check:**
   - `dateTime (20261215000000) == lastDateTime_ (20261215000000)` and `inId (163) > maxInId_ (162)` → `dateTimeMonotonic_` stays **`true`**!
5. **Update maps & secondary posting lists (append `idx = 12`):**
   - `rowByInId_[163] = 12`
   - `byDealer_[102].push_back(12)`
   - `byBroker_[4].push_back(12)`
   - `byExch_[1].push_back(12)`
   - `byScrip_[0].push_back(12)`
   - `maxInId_ = 163`, `stats_.appliedTrades++`

---

## 8. Stage 6 — Query Execution (`Engine::queryTrades`)

File: [engine/query_service.cpp](../engine/query_service.cpp)

Example query (CLI or API):
```powershell
.\sql_poller_test.exe --polls 1 --userrole BROKER --usercode BFJ047 `
  --filter SecurityType=OPTFUT --filter BuySellFlag=Buy `
  --sort TradePrice:DESC --limit 3 --pages 2 --show
```

Step-by-step inside `queryTrades()`:
1. **Normalize `orderBy`:** `[{TradePrice, DESC}]` has no `InId` → auto-appends `InId DESC` (direction copied from `orderBy.front().dir`).
   - `displayOrder = [TradePrice DESC, InId DESC]`
   - `effectiveOrder = [TradePrice DESC, InId DESC]` (not `BACKWARD`, so not flipped).
2. **Compile filters:**
   - `SecurityType Eq "optfut"` (lowercased once).
   - `BuySellFlag Eq 1`.
3. **Pick smallest candidate list:**
   - `UserRole::Broker`, `userCode = 4` (`BFJ047`) → `SingleList = &byBroker_[4]` (**52 rows** instead of scanning all 150!).
4. **General path** (because custom sort + filters are active):
   - Single loop over the 52 rows in `byBroker_[4]`.
   - Row `163` passes both filters (`OPTFUT` and `Buy`) → increments `totalRecords` (counted **before** cursor seek!).
   - Maintains a bounded max-heap of size `take = limit + 1 = 4` ordered by `(TradePrice DESC, InId DESC)`.
   - After scanning all 52 rows: `totalRecords = 15`.
5. **Sort heap, trim sentinel, emit flags & cursors:**
   - Trims 4th row → `hasMore = true`.
   - `hasNextPage = true`, `hasPreviousPage = false` (`FORWARD`, `hasCursor = false`).
   - `rowIndices = [idx(163), idx(271), idx(162)]`.
   - `startCursor = [TradePrice=4531.5000, InId=163]`
   - `endCursor   = [TradePrice=1992.5000, InId=162]`
   - **Time: ~8–17 µs (0 SQL queries!).**

### What Happens on Page 2 (`FORWARD`) & Going `BACKWARD`?
- **Page 2 `FORWARD`:** pass `hasCursor = true`, `seekCursor = endCursor (1992.5000, 162)`.
  - Counts `totalRecords = 15` (same before cursor seek!), skips rows `>= (1992.5000, 162)`, returns next 3 rows `[275, 160, 158]` in **~2.7 µs**.
- **Back to Page 1 (`BACKWARD`):** pass `backward = true`, `hasCursor = true`, `seekCursor = page2.startCursor`.
  - Flips `effectiveOrder` to `[TradePrice ASC, InId ASC]`, grabs rows after `page2.startCursor` in ASC order, trims sentinel, **reverses back to DESC display order**, and returns `[163, 271, 162]` with `hasNextPage = true`, `hasPreviousPage = false`.

---

## 9. Stage 7 — Hydration (Only the 3 Returned Rows)

Only for the 3 `uint32_t` indices in `TradePage::rowIndices` (never all 150 or 1,000,000 rows!), the API/CLI layer resolves IDs back to display text:
```text
inID=163 | dt=20261215000000 | MCX | usr=CNTRL-EX | brk=BFJ047 | GOLD PE 20261231 | OPTFUT | Buy | qty=10 | px=4531.50
```
- `codes.exchanges.name(r.exchange)` → `"MCX"`
- `codes.dealers.name(r.userId)` → `"CNTRL-EX"`
- `codes.brokers.name(r.accountCode)` → `"BFJ047"`
- `eng.resolveString(r.scripDesc)` → `"GOLD"`
- `eng.resolveString(r.securityType)` → `"OPTFUT"`
- `r.tradePrice / 10000.0` → `4531.50`

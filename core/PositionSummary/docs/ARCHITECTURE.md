# RMS PositionSummary Engine — Architecture & Operations Guide

A single-writer, zero-lock, fixed-point C++14 engine that replaces SQL Server's `PositionSummary` / `DealerPosition` / `BrokerPosition` aggregation and the `LivePosition_*Summary_New2_V2` + `[Friskit].[Get_PositionSummary_V2]` read path for ultra-low-latency RMS.

---

## 1. End-to-End Dataflow

```mermaid
flowchart LR
    subgraph Sources["Upstream Sources"]
        TB["tbTradeBook\n(BOD opening + live trades)"]
        MD["Market Data LTP\n(Exchange Broadcast)"]
        FX["FX Feed\n(Currency -> BaseCur)"]
        MS["Margin.Margin_Summary\n(NSEFO/BSEFO/MCXCO/NSECO)"]
        SP["Trans_SpanMargin\n(NSEEQ)"]
        EQ["Trans_ExpMarginCO\n(NSEEQ)"]
        DP["Friskit.ExposureLimitFile\n(Ledger + Deposits)"]
        CF["Master_FitiskRates /\nConfig_AssetParam / Config_DealerMap"]
    end

    subgraph Engine["Single-Writer Core (Pinned CPU Core, No Locks)"]
        DD["TradeDeduplicator\n(sourceId, tradeId, version)\n+ seqNo gap tracker"]
        BR["BaseRow Store\n(dealer, broker, instr)"]
        POS["DealerPos & BrokerPos\n(AggRow, delta-updated)"]
        SUM["DealerSum & BrokerSum\n(SummaryAgg, signed exposure)"]
        MG["MarginOverlayStore\n(Margin_Summary + MaxTradeDate\n+ SpanMargin)"]
        RL["RoleIndex\n(Group->Dealers/Brokers,\nBroker->Dealers)"]
    end

    subgraph Read["Snapshot / Query / Persistence"]
        PUB["publishSummarySnapshots()\nbuildPositionSnapshots()"]
        QRY["querySummary()\n(replaces Get_PositionSummary_V2)"]
        SQL["Optional Async SQL Writer\n(audit + shadow diff)"]
    end

    TB --> DD --> BR
    TB --> RL
    MD --> BR
    FX --> BR
    MS & SP --> MG --> SUM
    EQ & DP --> SUM
    CF --> BR & SUM & RL
    BR -->|qty/val + mtm/exp deltas| POS
    BR -->|mtm/exp deltas| SUM
    POS & SUM & RL --> PUB & QRY
    PUB --> SQL
```

---

## 2. How Each Module Works

| Folder / File | Responsibility | Hot Path? |
|---|---|---|
| `types/types.hpp` | Interned IDs, unit aliases (`Px4`, `Val4`, `Cents`, `Rate6`), enums, `KeyHash`, exchange routing helpers (`marginSummaryExch`, `isMarginSummaryExch`, `isNseEqExch`, `usesNseFitiskRate`, `matchesSegment`), `CalcConfig`. | Yes (inline) |
| `types/fixed_math.hpp` | Portable exact 128-bit multiply-divide (`__int128` on 64-bit GCC/Clang, software fallback on 32-bit MinGW/MSVC). Zero floating-point drift, zero overflow. `applyRate()` skips math when `rate == kRateOne`. | Yes (inline) |
| `rows/events.hpp` | Inbound binary event structs (`TradeEvt`, `MarginSummaryEvt`, `SpanMarginEntry`, `EqExpMarginEvt`, `DepositEvt`). | Contract |
| `rows/rows.hpp` | Pure contiguous data structs: `Instrument`, `FxEntry`, `BaseRow`, `AggRow`, `SummaryAgg`, `PositionSnapshot`, `SummaryRowView`, `SummaryTotals`. | Yes (data layout) |
| `rows/calc.hpp` | Pure inline calculations: `computePnlCents`, `derive`, `computeSummaryView`, `makePositionSnapshot`, `addToTotals`. | Yes (inline) |
| `engine/trade_dedup.hpp` | `TradeDeduplicator`: rejects duplicate/older trade versions per `(sourceId, tradeId)`, returns previous leg for amend/cancel negation, tracks monotonic feed `seqNo` gaps per source. | Trade path |
| `access/role_index.{hpp,cpp}` | `RoleIndex`: maintains `GROUP -> Dealers` (from `Config_DealerMap`), plus dynamic `GROUP -> Brokers` and `BROKER -> Dealers` learned on every trade. | Trade + Query |
| `margin/margin_store.{hpp,cpp}` | `MarginOverlayStore`: stores `Margin.Margin_Summary` (with global per-exchange `MaxTradeDate` staleness gate) and `Trans_SpanMargin`, both keyed **without currency** matching SQL joins. Preserves overlays arriving before the first trade. | Overlay + Read |
| `engine/engine.{hpp,cpp}` | Lean coordinator owning contiguous row vectors and executing `onTrade()`, `onTick()`, `onFxRate()`, `flushDirty()`, `setAssetMultiplier()`. | **Hot core** |
| `engine/overlay_dispatch.cpp` | Routes `onMarginSummary`, `onSpanMarginSnapshot`, `onEqExpMarginSnapshot`, `onDeposit`, `onDepositsSnapshot`. | Overlay path |
| `engine/query_service.cpp` | `publishSummarySnapshots()`, `buildPositionSnapshots()`, `querySummary()` — applies role filter, segment filter, lazy averages (`BuyAvg`/`SellAvg`/`OpPrice`), and totals. | Read path |

---

## 3. Core Mechanics (Why It Is Fast & Exact)

1. **Incremental Delta Graph (O(1) per affected row)**
   - Every `BaseRow` (one per `(dealer, broker, instr)`) pre-caches 4 integer array indices: `dealerPos`, `brokerPos`, `dealerSum`, `brokerSum`.
   - `onTrade()` updates qty/val deltas once (`applyTradeLeg`), then recomputes `mtm/exposure/baseCur` deltas (`refreshPrice`).
   - `onTick()` updates **only** `mtm/exposure/baseCur` deltas — never touches qty/val or averages.
   - `onFxRate()` updates **only** `mtmBase/expBase` deltas via `fx_[currency].bases`.
   - Zero hash-map lookups during `onTick()`, `onFxRate()`, or `refreshPrice()`.

2. **Exact Fixed-Point Units**
   - `Px4` (`int64_t`): price × 10⁴ (SQL `numeric(15,4)`).
   - `Val4` (`int64_t`): unmultiplied `qty * price4` × 10⁴. Keeping it unmultiplied keeps `BuyAvg` / `SellAvg` / `OpPrice` exact and makes live `Config_AssetParam` multiplier updates instant.
   - `Cents` (`int64_t`): money × 10² (SQL `numeric(20,2)` / `numeric(30,2)`), rounded half-away-from-zero.
   - `Rate6` (`int64_t`): FX or margin rate × 10⁶ (`1.0 = 1'000'000`).
   - `AggRow::exposure` and `SummaryAgg::exposure` stay **signed** internally; `ABS()` is applied only inside `calc::computeSummaryView()` after summing across all rows.

3. **Tick Coalescing (`CalcConfig::coalesceTicks`)**
   - `false`: every `onTick()` refreshes all `BaseRow`s holding that instrument immediately.
   - `true`: `onTick()` only overwrites `in.ltp` and pushes `instrId` onto `dirtyInstrs_`. Calling `flushDirty()` at the end of a poll batch (or every 50–250 µs) collapses burst ticks on hot index options into a single refresh.
   - `onTrade()` always flushes immediately so fills and role visibility are never delayed.

4. **Zero-Lock Threading Model (Production Integration)**
   - Run `Engine` on **one pinned CPU core**.
   - Feed all upstream streams through lock-free SPSC queues (strings interned to `uint32_t` IDs **at ingress**).
   - Periodically copy/publish `publishSummarySnapshots()` into a **double-buffered flat snapshot** (or SeqLock slots) so HTTP/WebSocket readers never lock or touch engine memory.
   - Keep cold metadata (`Symbol`, `DealerName`, `ExpiryDate`, `Exchange` string) in side lookup arrays in the API/publish layer.

5. **Startup Recovery**
   1. Load `Config_AssetParam`, `Master_FitiskRates`, `Config_DealerMap` (`setGroupDealers`), and FX rates.
   2. Load latest `Margin.Margin_Summary`, `Trans_SpanMargin`, `Trans_ExpMarginCO`, and `Friskit.ExposureLimitFile` snapshots (overlays arriving before trades are safely preserved).
   3. Load BOD opening legs (`isOpenPos = true`) and replay `tbTradeBook` from checkpoint `seqNo + 1` via `onTrade()`.
   4. Attach live tradebook, LTP, FX, and margin streams.

---

## 4. Benchmark Guide & Units

`tests/bench_engine.cpp` measures:
- **`total=... ms`**: total wall-clock milliseconds for all `n` operations.
- **`rate=... /s`**: throughput (operations per second).
- **`avg=... ns/op`**: average **nanoseconds per operation** = `(totalMs * 1,000,000) / n`.
  - Conversion: `1,000 ns = 1 µs (microsecond)`, `1,000,000 ns = 1 ms (millisecond)`.
- **`avg=... us/snapshot`**: average **microseconds** to materialize every broker + dealer `SummaryRowView`.

### Important Measurement Note
- The benchmark on **32-bit MinGW GCC 6.3.0** uses average `ns/op` because MinGW 6.3.0's `std::chrono::high_resolution_clock` has ~1 ms tick resolution and lacks native `__int128` (so large 128-bit math falls back to software).
- In the 200-instrument benchmark (`~39,352` `BaseRow`s → **~197 `BaseRow`s per instrument**):
  - `onTrade`: ~3–5 µs/trade (~190k–324k trades/s).
  - `onTick(sync)`: ~48.8 µs/tick ÷ 197 rows ≈ **~248 ns per `BaseRow` refresh** (~20.5k ticks/s).
  - `onTick+flush/256`: ~15.1 µs/tick (~66.1k ticks/s) under hot-symbol bursts.
  - `publishSummarySnapshots`: **~11–13 µs** for 20 broker + 100 dealer rows.
- To measure true single-event **p50 / p95 / p99 / p99.9** in production: run on **64-bit Linux (GCC/Clang with native `__int128`)** or **64-bit MSVC** using `clock_gettime(CLOCK_MONOTONIC)` / `QueryPerformanceCounter` (or `rdtsc` with warmup).

---

## 5. Build & Test Commands

```powershell
# MinGW direct build (from d:\RMS\core\PositionSummary)
$srcs = @(
  'access\role_index.cpp',
  'margin\margin_store.cpp',
  'engine\engine.cpp',
  'engine\overlay_dispatch.cpp',
  'engine\query_service.cpp'
)
g++ -std=c++14 -O2 -Wall -Wextra -Wpedantic @srcs tests\reconcile_test.cpp -o tests\reconcile_test.exe
.\tests\reconcile_test.exe

g++ -std=c++14 -O2 -Wall -Wextra -Wpedantic @srcs tests\bench_engine.cpp -o tests\bench_engine.exe
.\tests\bench_engine.exe
```

With CMake (Linux/macOS/Windows):
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

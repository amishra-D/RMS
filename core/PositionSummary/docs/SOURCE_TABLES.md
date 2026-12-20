# Source Tables & SQL Parity Reference

Maps every SQL Server table, view, and stored procedure to its exact C++ event, storage struct, and calculation rule in `core/PositionSummary`.

---

## 1. Upstream Source Tables (Inputs to the Engine)

| SQL Source Table / Feed | Key Columns Used | Engine API / Event | Join Key in Engine | Notes |
|---|---|---|---|---|
| **`tbTradeBook`** (live broadcast + replay) | `Source/Exchange`, `TradeId`, `SeqNo`, `Version/Cancel`, `UserID` (`Dealer`), `AccountCode` (`Broker`), instrument key, `Qty`, `Price`, `Buy/Sell` | `Engine::onTrade(TradeEvt)` | `(sourceId, tradeId)` dedup; `(dealer, broker, instr)` position | Also drives dynamic `GROUP -> Brokers` and `BROKER -> Dealers` visibility in `RoleIndex`. |
| **Opening positions (BOD)** | `OpQty`, `OpPrice`, `OpValue` | `Engine::onTrade(TradeEvt)` with `isOpenPos = true` | `(dealer, broker, instr)` | Populates `oBQty`/`oSQty`/`oBVal`/`oSVal`. |
| **Market Data LTP Broadcast** *(live feed, not SQL)* | Instrument key, `LTP` | `Engine::onTick(InstrId, Px4, ts)` | `InstrId` | Updates `Instrument::ltp`; skips unchanged LTP; refreshes only `in.bases`. |
| **FX Rate Feed** *(live/EOD feed)* | `Currency`, rate to base currency | `Engine::onFxRate(CurrencyId, Rate6, ts)` | `CurrencyId` | Base currency = `kRateOne` (`1,000,000`). Updates only `MtM_BaseCur` and `Exp_BaseCur`. |
| **`Margin.Margin_Summary`** | `EntityType` (`'B'/'D'`), `EntityId`, `Exchange`, `TradeDate`, `SnapshotId`, `ExposureMargin`, `TotalReqMaint`, `TotalMargin`, `T1_ExposureMargin`, `T1_TotalReqMaint`, `T1_TotalMargin` | `Engine::onMarginSummary(MarginSummaryEvt)` | `(EntityType, EntityId, MsExch)` — **no Currency** | Maps `MCX -> MCXCO`. Global `MaxTradeDate` per `MsExch`: stale rows resolve to **`0`**. Negative values clamped to `0`. |
| **`Trans_SpanMargin`** | `SpanMargin_Portfolio` (`~B`/`~D`), `SpanMargin_ExchangeSegment`, `SpanMargin_TotalReqInit` | `Engine::onSpanMarginSnapshot(...)` | `(EntityType, EntityId, Exch)` — **no Currency** | Negative entries clamped to `0`. Normalize `NSE-FO -> NSEFO`, `BSE-FO -> BSEFO`, `MCX-FO -> MCX`, `NSE-CO -> NSECO` at ingress. Used by `NSEEQ`. |
| **`Trans_ExpMarginCO`** | `DType` (`'B'/'D'`), `Dealer`, `Exchange`, `Currency`, `Exposure`, `TotalMargin`, `ExpMargin_ExpMarginT1` | `Engine::onEqExpMarginSnapshot(...)` | `(EntityType, EntityId, Exch, Currency)` | Used by `NSEEQ` only: overrides `Exposure` and supplies `ExpMargin` + `T1_ExpMrgn`. |
| **`Friskit.ExposureLimitFile`** | `DealerType` (`'B'/'D'`), `Dealer`, `Exchange`, `Currency`, `LedgerBalance`, `MarginDeposits`, `CollateralValue` | `Engine::onDeposit(...)` / `onDepositsSnapshot(...)` | `(EntityType, EntityId, Exch, Currency)` | `OpngPL = SUM(LedgerBalance)`, `marginDeposits = SUM(MarginDeposits + CollateralValue)`. |
| **`Master_FitiskRates`** | `FitiskRates_ExpMarginNSE`, `FitiskRates_ExpMarginIFSC` | `Engine::setFitiskRates(FitiskRates)` | Global | Used by fallback (`ELSE`) exchanges. |
| **`Config_AssetParam`** | Instrument `Multiplier` | `Engine::setAssetMultiplier(InstrId, mult, ts)` | `InstrId` | Applied in `calc::derive()`, never baked into trade `BuyAvg`/`SellAvg`. |
| **`Config_DealerMap`** | `GroupCode`, `DealerCode`, `DealerName` | `Engine::setGroupDealers(GroupId, dealers)` | `GroupId` / `DealerId` | `DealerName` lives in cold metadata in the API/UI layer (fallback to `Dealer` code). |

> **Pre-trade overlay safety:** If `Margin_Summary`, `Trans_SpanMargin`, `Trans_ExpMarginCO`, or `ExposureLimitFile` arrives before the first trade for an entity/exchange/currency, it is stored and automatically attached when the first trade arrives. It is **hidden** from output until a backing position exists (matching SQL's driving `FROM dbo.PositionSummary LEFT JOIN ...`).

---

## 2. Derived SQL Objects Replaced by the Engine

These SQL tables/views/procs are **outputs** (not inputs). Keep them only as optional async SQL audit mirrors or shadow-reconciliation targets:

| SQL Object | Replaced By |
|---|---|
| `dbo.PositionSummary` | `Engine::bases()` (`BaseRow` store) |
| `dbo.DealerPosition` | `Engine::dealerPos()` + `buildPositionSnapshots(EntityType::Dealer)` |
| `dbo.BrokerPosition` | `Engine::brokerPos()` + `buildPositionSnapshots(EntityType::Broker)` |
| `dbo.LivePosition_BrokerSummary_New2_V2` | `publishSummarySnapshots()` (`brokerOut`) |
| `dbo.LivePosition_Summary_New2_V2` | `publishSummarySnapshots()` (`dealerOut`) |
| `[Friskit].[Get_PositionSummary_V2]` | `Engine::querySummary(SummaryQuery, outRows, outTotals)` (+ sorting/cursor pagination in API layer) |

---

## 3. Exchange-Branching Truth Table (`calc::computeSummaryView`)

| Column | `IsMS` (`NSEFO`, `BSEFO`, `MCX`, `NSECO`) | `IsEQ` (`NSEEQ`) | `ELSE` (e.g. `NSEIFSC`, `BSEEQ`) |
|---|---|---|---|
| **`OpngPL`** | `SUM(LedgerBalance)` | `SUM(LedgerBalance)` | `SUM(LedgerBalance)` |
| **`DayPL`** | `ROUND(SUM(MtM), 2)` | `ROUND(SUM(MtM), 2)` | `ROUND(SUM(MtM), 2)` |
| **`NetPL`** | `OpngPL + DayPL` | `OpngPL + DayPL` | `OpngPL + DayPL` |
| **`Exposure`** | `ABS(SUM(Exposure))` | `Trans_ExpMarginCO.Exposure` | `ABS(SUM(Exposure))` |
| **`ExpMargin`** | `Margin_Summary.ExposureMargin` *(fresh)* | `Trans_ExpMarginCO.TotalMargin` | `Exposure × FitiskRate` |
| **`SpanMargin`** | `Margin_Summary.TotalReqMaint` *(fresh)* | `max(0, Trans_SpanMargin.TotalReqInit)` | `0.00` |
| **`TotMargin`** | `Margin_Summary.TotalMargin` *(fresh)* | `ExpMargin + SpanMargin` | `Exposure × FitiskRate` |
| **`marginDeposits`** | `SUM(MarginDeposits + CollateralValue)` | same | same |
| **`ShortMargin`** | `deposits >= TotMargin ? 0 : deposits - TotMargin` | same | same |
| **`T1_ExpMrgn`** | `Margin_Summary.T1_ExposureMargin` *(fresh)* | `expMrgnT1 > 0 ? expMrgnT1 : expMrgn` | `Exposure × FitiskRate` |
| **`T1_SpanMargin`** | `Margin_Summary.T1_TotalReqMaint` *(fresh)* | `SpanMargin` | `0.00` |
| **`T1_TotMrgn`** | `Margin_Summary.T1_TotalMargin` *(fresh)* | `T1_ExpMrgn + SpanMargin` | `Exposure × FitiskRate` |
| **`T1_ShortMargin`** | vs `T1_TotMrgn` | vs `(expMrgnT1 > 0 ? expMrgnT1 : 0) + SpanMargin` *¹* | vs `Exposure × FitiskRate` |

*(fresh)* = `row.TradeDate == maxTradeDate[MsExch]`, otherwise **`0.00`**. Negatives in `Margin_Summary` and `Trans_SpanMargin` are clamped to `0`.

---

## 4. Segment Filters (`Get_PositionSummary_V2`)

| `@Segment` | Matched Exchanges |
|---|---|
| `ALL` | All exchanges |
| `FO` | `NSEFO`, `BSEFO`, `NSEIFSC` |
| `EQ` | `NSEEQ`, `BSEEQ` |
| `CO` | Everything not in `FO` or `EQ` (e.g. `MCX`, `NSECO`) |

---

## 5. Open Business Decisions (Currently Matching SQL Verbatim)

1. *¹* **`NSEEQ` `T1_ShortMargin` fallback:** Controlled by `CalcConfig::strictSqlT1ShortFallback` (default `true`). When `expMrgnT1 == 0`, SQL sets `T1_TotMrgn = expMrgn + EqSpan` but computes `T1_ShortMargin` against `0 + EqSpan`. Set `false` to unify them once confirmed.
2. **`BSEEQ` `FitiskRates` bucket:** In SQL, `BSEEQ` is missing from `IN ('NSEFO','NSEEQ','BSEFO','MCX','NSECO')` (and `'NSEEQ'` is duplicated), so `BSEEQ` currently uses `FitiskRates_ExpMarginIFSC`. Confirm whether `BSEEQ` should move into `usesNseFitiskRate()` in `types/types.hpp`.
3. **`T1_SpanMargin` in `Get_PositionSummary_V2`:** Both SQL views return `T1_SpanMargin`, while the stored proc currently omits it from its `SELECT` list. The engine computes and exposes `t1SpanMargin` and `totalT1SpanMargin`.

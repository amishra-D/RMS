# LiveTrades Engine — Source Tables & SQL Parity Reference (`[Friskit].[GetAllTrades_V3]`)

Maps upstream SQL Server tables, stored-procedure parameters, all 25 output columns, filter/sort enums, and behavioral parity rules to `core/LiveTrades` (`GET /report/get-all-trades/v3`).

For module layout, dataflow, fast-path mechanics, and operational guidance, see [ARCHITECTURE.md](./ARCHITECTURE.md).

---

## 1. Upstream Source Tables (Inputs to the Engine)

| SQL Source Table | Key Columns Used | Engine API / Storage | Purpose |
|---|---|---|---|
| **`tbTradeBook`** (replay + live trades) | All 25 trade columns (see Section 2), notably `InId`, `DateTime`, `UserID` (`DealerId`), `AccountCode` (`BrokerId`), `Exchange` (`ExchId`), `ScripCode` (`ScripId`) | `Engine::onTrade(TradeInput)` / `Engine::onTrade(TradeRow)` | Appends deduplicated rows to `rows_`, tracks `inId` in `rowByInId_`, and updates `byDealer_`, `byBroker_`, `byExch_`, and `byScrip_`. |
| **`Config_DealerMap`** | `GroupCode` (`GroupId`), `DealerCode` (`DealerId`) | `Engine::setGroupDealers(GroupId, dealers)` | Deduplicates dealers per group into `groupDealersVec_` and `groupDealersSet_` for `UserRole::Group` scoping. |

> **Replaced read path:** `[Friskit].[GetAllTrades_V3]` is replaced by `Engine::queryTrades(const TradeQuery&)`. Row/string hydration for `@ColDef` happens in the API/serializer layer using `TradePage::rowIndices`, `Engine::row(idx)`, and `Engine::resolveString(id)`.

---

## 2. Exact 25-Column Schema (`FieldId` & `TradeRow::nullMask`)

Bit `i` of `TradeRow::nullMask` (`uint32_t`) corresponds to `static_cast<uint8_t>(FieldId::...)` (`1 = SQL NULL`). Helper functions: `nullBit(f)`, `isStringField(f)`, `isFieldNull(r, f)`, `setFieldNull(r, f, isNull)`, `getFieldI64(r, f)`.

| Bit | `FieldId` | `TradeRow` Member | C++ Type | Kind | SQL / Notes |
|---:|---|---|---|---|---|
| 0 | `InId` | `inId` | `int64_t` | Numeric | Unique identity + mandatory `ORDER BY` tiebreaker |
| 1 | `SqlDateTime` | `sqlDateTime` | `int64_t` | Numeric | Epoch ticks (e.g., microseconds/milliseconds) |
| 2 | `DateTime` | `dateTime` | `int64_t` | Numeric | Default primary sort key |
| 3 | `TradeNum` | `tradeNum` | `StrId` | String | Interned in `StringPool` (`0` = empty/NULL) |
| 4 | `OrderNum` | `orderNum` | `StrId` | String | Interned in `StringPool` |
| 5 | `UserId` | `userId` | `DealerId` (`uint32_t`) | Numeric | `tbTradeBook.UserID`; `DEALER` / `GROUP` role scope; indexed by `byDealer_` |
| 6 | `TerminalId` | `terminalId` | `StrId` | String | Interned in `StringPool` |
| 7 | `CtclId` | `ctclId` | `StrId` | String | Interned in `StringPool` |
| 8 | `AlgoId` | `algoId` | `StrId` | String | Interned in `StringPool` |
| 9 | `AccountCode` | `accountCode` | `BrokerId` (`uint32_t`) | Numeric | `tbTradeBook.AccountCode`; `BROKER` role scope; indexed by `byBroker_` |
| 10 | `MemberCode` | `memberCode` | `StrId` | String | Interned in `StringPool` |
| 11 | `ScripCode` | `scripCode` | `ScripId` (`uint32_t`) | Numeric | `tbTradeBook.ScripCode`; indexed by `byScrip_` |
| 12 | `Exchange` | `exchange` | `ExchId` (`uint16_t`) | Numeric | `tbTradeBook.Exchange`; indexed by `byExch_` |
| 13 | `OptType` | `optType` | `uint8_t` | Numeric | `OptType` enum: `0 = None`, `1 = CE`, `2 = PE` |
| 14 | `ExpiryDate` | `expiryDate` | `int32_t` | Numeric | `YYYYMMDD` (`0 = NULL`) |
| 15 | `StrikePrice` | `strikePrice` | `Px4` (`int64_t`) | Numeric | Fixed-point price scaled × 10⁴ |
| 16 | `ScripDesc` | `scripDesc` | `StrId` | String | SQL `ScripDescription`; interned in `StringPool` |
| 17 | `BuySellFlag` | `buySellFlag` | `uint8_t` | Numeric | `0 = Sell`, `1 = Buy` |
| 18 | `TradeQty` | `tradeQty` | `int32_t` | Numeric | Trade quantity |
| 19 | `TradePrice` | `tradePrice` | `Px4` (`int64_t`) | Numeric | Fixed-point price scaled × 10⁴ |
| 20 | `MainTradeId` | `mainTradeId` | `StrId` | String | Interned in `StringPool` |
| 21 | `SecurityType` | `securityType` | `StrId` | String | Interned in `StringPool` |
| 22 | `RefText` | `refText` | `StrId` | String | SQL `ReferenceText`; interned in `StringPool` |
| 23 | `PendingQty` | `pendingQty` | `int32_t` | Numeric | Pending quantity |
| 24 | `CustomId` | `customId` | `StrId` | String | Interned in `StringPool` |

- `TradeInput` mirrors these exact 25 columns (plus `nullMask`), using `std::string` for the 11 string fields prior to interning.
- `getFieldI64()` returns the numeric value (or `StrId` cast to `int64_t` for string fields).

---

## 3. Stored-Procedure Parameter & Result Mapping

| SQL Parameter / Output | C++ Equivalent (`TradeQuery` / `TradePage` / API Layer) |
|---|---|
| `@ColDef` | Handled by API/serializer when hydrating `TradePage::rowIndices` via `row(idx)` and `resolveString(id)` |
| `@UserCode`, `@UserRole` | `userCode`, `role` (`UserRole::Broker` → `AccountCode`, `Dealer` → `UserID`, `Group` → `Config_DealerMap`, `Admin` / `SuperAdmin` / other → unscoped) |
| `@Limit` | `limit` (defaults to `100`; in `query_service.cpp`, `q.limit < 1` resets to `100` — see Section 6) |
| `@FilterClause` + `@DynamicValues` | `std::vector<FilterPred> filters` (ANDed typed predicates; excludes cursor) |
| `@OrderByClause` / `@ReverseOrderByClause` | `std::vector<SortKey> orderBy` (empty defaults to `DateTime DESC, InId DESC`; auto-appends `InId` using `orderBy.front().dir` if omitted; all directions inverted internally when `backward == true`) |
| `@SeekClause` + `@TokenColumns` | `std::vector<CursorValue> seekCursor` (active only when `hasCursor && seekCursor.size() == displayOrder.size()`) |
| `@Direction` | `bool backward` (`false` = `FORWARD`, `true` = `BACKWARD`) |
| `@HasCursor` | `bool hasCursor` |
| Result set 1 (page rows) | `TradePage::rowIndices` (always returned in display `orderBy` order) |
| Result set 2 (metadata) | `hasNextPage`, `hasPreviousPage`, `startCursor`, `endCursor`, `totalRecords` (role + filters only, **before** cursor seek) |

---

## 4. Enums & Filter Operators

### `UserRole`
| Enumerator | Value | Scope Rule |
|---|---:|---|
| `Admin` | `0` | Unscoped (all rows) |
| `SuperAdmin` | `1` | Unscoped (all rows) |
| `Broker` | `2` | `AccountCode == userCode` (`byBroker_`) |
| `Group` | `3` | `UserID ∈ Config_DealerMap[userCode]` (`groupDealersVec_` / `groupDealersSet_`) |
| `Dealer` | `4` | `UserID == userCode` (`byDealer_`) |

### `FilterOp`
| Enumerator | Value | Numeric Behavior | String Behavior (ASCII CI) | NULL Field Behavior |
|---|---:|---|---|---|
| `Eq` | `0` | `val == f.i64` (also eligible for posting-list switch on `UserId`, `AccountCode`, `Exchange`, `ScripCode`) | `val == lower(f.str)` | `false` |
| `Neq` | `1` | `val != f.i64` | `val != lower(f.str)` | `false` |
| `In` | `2` | `val ∈ f.inI64` (`unordered_set` when size > 8, else linear scan) | `val ∈ lower(f.inStr)` | `false` |
| `Gt` / `Gte` / `Lt` / `Lte` | `3`–`6` | Numeric comparison against `f.i64` | Lexicographic comparison against `lower(f.str)` | `false` |
| `Contains` | `7` | Unsupported (`false`) | Substring match (`find != npos`) | `false` |
| `StartsWith` | `8` | Unsupported (`false`) | Prefix match (`compare(0, len, ...) == 0`) | `false` |
| `IsNull` | `9` | `true` iff NULL bit set | `true` iff NULL bit set | `true` |
| `IsNotNull` | `10` | `true` iff NULL bit clear | `true` iff NULL bit clear | `false` |

### `SortDir` & `OptType`
- `SortDir`: `Asc = 0`, `Desc = 1`.
- `OptType`: `None = 0`, `CE = 1`, `PE = 2`.

---

## 5. SQL Parity Rules & Edge Cases

1. **NULL comparisons in filters:** Only `IsNull` and `IsNotNull` can match a NULL column; all other `FilterOp` comparisons return `false`.
2. **NULL ordering in sort & cursor seek:** Matches SQL Server — `NULL` is strictly smaller than any non-NULL value (first in `ASC`, last in `DESC`), and two `NULL`s compare equal.
3. **Case-insensitive string collation:** All string filter comparisons, sorting, and cursor seeks use ASCII-lowercased copies stored in `StringPool::lower_` (`StringPool::compareCI`).
4. **Pagination flags (`HasNextPage` / `HasPreviousPage`):**
   - `FORWARD` (`backward == false`): `hasNextPage = hasMore`, `hasPreviousPage = q.hasCursor` (on empty candidate set: `hasNextPage = false`, `hasPreviousPage = q.hasCursor`).
   - `BACKWARD` (`backward == true`): `hasPreviousPage = hasMore`, `hasNextPage = true` (always `true` per `GetAllTrades_V3`, including on empty candidate sets: `hasPreviousPage = false`, `hasNextPage = true`).
5. **`TotalRecords` timing:** Counted across role + filters **before** applying `seekCursor`.
6. **`InId` tiebreaker direction:** When `orderBy` omits `InId`, it is appended with `orderBy.front().dir` (not necessarily the last sort key's direction).
7. **String cursor resolution:** On non-NULL string cursor fields, `compileCursor()` uses lowercased `CursorValue::str` when non-empty, falling back to `StringPool::getLower(StrId(CursorValue::i64))`. `buildCursor()` always populates both `i64` (`StrId`) and `str` for non-NULL string cursor values.
8. **Empty `Group` / unknown key:** A `Group` with no mapped dealers or no trades, or an `Eq` filter on `UserId`/`AccountCode`/`Exchange`/`ScripCode` whose value is absent from its posting-list map, returns immediately via the empty candidate path (`totalRecords = 0`).

---

## 6. Known Doc / Comment Discrepancies

- **`TradeQuery::limit` lower bound:** The comment in `engine/query_service.hpp` (`// clamped to >= 1`) implies `limit < 1` clamps to `1`, whereas `engine/query_service.cpp` actually resets `q.limit < 1` to `100` (`const int32_t limit = q.limit < 1 ? 100 : q.limit;`).

---

## 7. Build & Test Commands

See [ARCHITECTURE.md](./ARCHITECTURE.md#5-build-test--benchmark) for CMake and direct MinGW `g++` commands (note that `**/tests/` is ignored by `.gitignore`, so `tests/reconcile_test.cpp` and `tests/bench_engine.cpp` are local-only).

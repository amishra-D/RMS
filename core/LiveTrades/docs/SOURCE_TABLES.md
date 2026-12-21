# LiveTrades Engine — SQL Parity Reference (`[Friskit].[GetAllTrades_V3]`)

Single-writer, append-only C++14 trade blotter engine replacing SQL Server's `GetAllTrades_V3` read path (`GET /report/get-all-trades/v3`).

---

## 1. Architecture Summary

- **Hot storage (`rows_`):** contiguous `std::vector<TradeRow>` containing all 25 columns. Strings are interned into `StringPool` as `StrId` (`0` = empty/NULL). Prices (`StrikePrice`, `TradePrice`) use fixed-point `Px4` (`int64_t`, × 10⁴) for exact keyset comparison. NULL state is tracked in a 32-bit `nullMask`.
- **Idempotency:** fast `maxInId_` check plus `rowByInId_` fallback for out-of-order replay.
- **Secondary posting lists:** `byDealer_`, `byBroker_`, `byExch_`, `byScrip_` hold `rowIdx` integers appended in ingestion order.
- **Role scope:** `groupDealersVec_` / `groupDealersSet_` populated from `Config_DealerMap`.
- **Query path:**
  1. Picks the smallest candidate posting list across role scope and equality filters (enforcing role check if switched to a filter list).
  2. **Fast path** (monotonic `(dateTime, inId)`, no filters, default sort `DateTime DESC, InId DESC` or flipped `ASC, ASC`): `totalRecords` is O(1), stops as soon as `limit + 1` rows are collected.
  3. **General path:** single pass counting `totalRecords` **before** cursor seek, keeping top `limit + 1` rows in a bounded heap (`O(N log limit)`).
  4. Re-reverses `BACKWARD` pages back to display order and emits exact `HasNextPage`, `HasPreviousPage`, `StartCursor`, `EndCursor`, and `TotalRecords`.

---

## 2. SP Parameter Mapping

| SQL Parameter | C++ Equivalent (`TradeQuery` / API Layer) |
|---|---|
| `@ColDef` | Handled by API/serializer when hydrating `TradePage::rowIndices` |
| `@UserCode`, `@UserRole` | `userCode`, `role` (`BROKER` → `AccountCode`, `DEALER` → `UserID`, `GROUP` → `Config_DealerMap`, else unscoped) |
| `@Limit` | `limit` (default `100`, clamped `>= 1`) |
| `@FilterClause` + `@DynamicValues` | `std::vector<FilterPred> filters` (ANDed typed predicates) |
| `@OrderByClause` / `@ReverseOrderByClause` | `std::vector<SortKey> orderBy` (auto-appends `InId` tiebreaker; flipped internally when `backward == true`) |
| `@SeekClause` + `@TokenColumns` | `std::vector<CursorValue> seekCursor` (matches `orderBy` 1:1) |
| `@Direction` | `bool backward` (`false` = `FORWARD`, `true` = `BACKWARD`) |
| `@HasCursor` | `bool hasCursor` |

---

## 3. Build & Test Commands

```powershell
# From C:\RMS\core\LiveTrades
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
.\build\bench_engine.exe
```

Direct `g++` (MinGW):
```powershell
g++ -std=c++14 -O2 -Wall -Wextra -Wpedantic engine\engine.cpp engine\query_service.cpp tests\reconcile_test.cpp -o tests\reconcile_test.exe
.\tests\reconcile_test.exe

g++ -std=c++14 -O2 -Wall -Wextra -Wpedantic engine\engine.cpp engine\query_service.cpp tests\bench_engine.cpp -o tests\bench_engine.exe
.\tests\bench_engine.exe
```

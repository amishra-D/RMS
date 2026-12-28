# RMS LiveTrades Engine (`core/LiveTrades`)

Single-writer, append-only C++17 trade blotter engine replacing SQL Server's `[Friskit].[GetAllTrades_V3]` read path (`GET /report/get-all-trades/v3`), with a lock-free SPSC ring buffer and pooled-TCP Windows ODBC poller.

## Documentation
- [docs/ARCHITECTURE.md](./docs/ARCHITECTURE.md) — module layout, dataflow, fast-path mechanics.
- [docs/SOURCE_TABLES.md](./docs/SOURCE_TABLES.md) — SQL table/SP mapping, 25-column `FieldId`/`nullMask` schema, enums, parity edge cases.
- [docs/ENGINE_DEEP_DIVE.md](./docs/ENGINE_DEEP_DIVE.md) — full internals, verified Fitmind benchmarks, eviction policy, cold-path blueprint, backlog.
- [docs/DATA_FLOW_EXAMPLE.md](./docs/DATA_FLOW_EXAMPLE.md) — step-by-step trace of one real Fitmind row (`inID = 163`) from SQL to hydrated API response.

## Directory Layout
```text
core/LiveTrades/
├── CMakeLists.txt
├── README.md
├── docs/          # ARCHITECTURE.md, SOURCE_TABLES.md, ENGINE_DEEP_DIVE.md
├── types/         # types.hpp (IDs, Px4, FieldId, FilterOp, SortKey, IntHash64)
├── rows/          # rows.hpp, string_pool.hpp, events.hpp (TradeEvent, EngineEvent)
├── ring/          # spsc_ring.hpp (lock-free cache-line-padded SPSCRingBuffer)
├── engine/        # engine.{hpp,cpp}, query_service.{hpp,cpp}
├── ingest/        # sql_poller.{hpp,cpp} (Windows ODBC pooled-TCP poller)
└── tests/         # gitignored local test, benchmark & CLI harnesses
```

---

## Prerequisites
- **CMake** ≥ 3.14 (optional CMake builds)
- **Compiler:** MSVC Build Tools 2022 (`vcvars64.bat`, x64) or MinGW `g++` (C++17)
- **Windows ODBC poller (`sql_poller`):** `ODBC Driver 17 for SQL Server` (or 18) + `odbc32.lib`
- **Optional ClickHouse (`RMS_WITH_CLICKHOUSE=ON`):** Git access for `FetchContent`; install OpenSSL dev libs only if enabling TLS (`RMS_CLICKHOUSE_OPENSSL=ON`).

> Note: `.gitignore` excludes `**/tests/`, `build/`, `.env*`, and `*.exe`/`*.obj`. The `tests/*.cpp` harnesses are local-only.

---

## 1. Build & Test with CMake (MSVC x64)

From **`C:\RMS`**:
```powershell
# Configure, build, and run CTest (ClickHouse OFF by default)
cmd.exe /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake -S core\LiveTrades -B core\LiveTrades\build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release && cmake --build core\LiveTrades\build && ctest --test-dir core\LiveTrades\build --output-on-failure'
```

### Enable Optional ClickHouse Dependency (`clickhouse-cpp v2.6.0`)
```powershell
# Plain TCP (no OpenSSL required)
cmd.exe /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake -S core\LiveTrades -B core\LiveTrades\build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DRMS_WITH_CLICKHOUSE=ON -DRMS_CLICKHOUSE_OPENSSL=OFF'

# With TLS / OpenSSL (e.g., ClickHouse Cloud; set OPENSSL_ROOT_DIR if needed)
cmd.exe /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake -S core\LiveTrades -B core\LiveTrades\build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DRMS_WITH_CLICKHOUSE=ON -DRMS_CLICKHOUSE_OPENSSL=ON -DOPENSSL_ROOT_DIR="C:\Program Files\OpenSSL-Win64"'
```

### Linux / macOS CMake (core engine only)
```bash
cmake -S core/LiveTrades -B core/LiveTrades/build -DCMAKE_BUILD_TYPE=Release
cmake --build core/LiveTrades/build
ctest --test-dir core/LiveTrades/build --output-on-failure
```

### Clean Rebuild
```powershell
Remove-Item -Recurse -Force core\LiveTrades\build
```

---

## 2. Direct Builds (No CMake)

### MSVC x64 (`vcvars64.bat`, from `C:\RMS`)
```powershell
# Reconcile unit tests
cmd.exe /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cl /nologo /std:c++17 /O2 /EHsc /W4 core\LiveTrades\engine\engine.cpp core\LiveTrades\engine\query_service.cpp core\LiveTrades\tests\reconcile_test.cpp /Fe:core\LiveTrades\tests\reconcile_test.exe /Fo:core\LiveTrades\tests\'

# Engine benchmark (synthetic)
cmd.exe /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cl /nologo /std:c++17 /O2 /EHsc /W4 core\LiveTrades\engine\engine.cpp core\LiveTrades\engine\query_service.cpp core\LiveTrades\tests\bench_engine.cpp /Fe:core\LiveTrades\tests\bench_engine.exe /Fo:core\LiveTrades\tests\'

# New SPSC ring + TradeEvent(480 B) benchmark (uses cached tbTradeBook.csv)
cmd.exe /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cl /nologo /std:c++17 /O2 /EHsc /W4 /D_CRT_SECURE_NO_WARNINGS core\LiveTrades\engine\engine.cpp core\LiveTrades\engine\query_service.cpp core\LiveTrades\tests\bench_new_ring.cpp /Fe:core\LiveTrades\tests\bench_new_ring.exe /Fo:core\LiveTrades\tests\'

# Live pooled-TCP ODBC poller -> SPSC -> Engine CLI
cmd.exe /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cl /nologo /std:c++17 /O2 /EHsc /W4 /D_CRT_SECURE_NO_WARNINGS core\LiveTrades\engine\engine.cpp core\LiveTrades\engine\query_service.cpp core\LiveTrades\ingest\sql_poller.cpp core\LiveTrades\tests\sql_poller_test.cpp odbc32.lib /Fe:core\LiveTrades\tests\sql_poller_test.exe /Fo:core\LiveTrades\tests\'
```

### MinGW `g++` (from `C:\RMS\core\LiveTrades`, if installed)
```powershell
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic engine\engine.cpp engine\query_service.cpp tests\reconcile_test.cpp -o tests\reconcile_test.exe
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic engine\engine.cpp engine\query_service.cpp tests\bench_engine.cpp -o tests\bench_engine.exe
```

---

## 3. Run Tests & Benchmarks (from `C:\RMS`)

```powershell
# Unit / SQL-parity tests
.\core\LiveTrades\tests\reconcile_test.exe

# Synthetic benchmark (optional trade count argument; default 2000000)
.\core\LiveTrades\tests\bench_engine.exe
.\core\LiveTrades\tests\bench_engine.exe 500000

# New SPSCRingBuffer + TradeEvent (480 B) latency & bulk throughput benchmark
.\core\LiveTrades\tests\bench_new_ring.exe
```

---

## 4. `.env` Format (for Live ODBC Poller)

Create `C:\RMS\.env` (gitignored — never commit real credentials):
```env
SERVER_DRIVER="ODBC Driver 17 for SQL Server"
SERVER_NAME=<host>
SERVER_PORT=<port>
SERVER_DATABASE=Friskit
SERVER_USERNAME=<username>
SERVER_PASSWORD="<password>"
```

---

## 5. Run Live ODBC Poller CLI (`sql_poller_test.exe`)

Run from `C:\RMS` (or `cd C:\RMS\core\LiveTrades\tests` and use `.\sql_poller_test.exe`). PowerShell requires `.\` for executables in the current folder, and quotes around filters containing `<` or `>`.

```powershell
# Show all CLI flags
.\core\LiveTrades\tests\sql_poller_test.exe --help

# Default smoke test (6 polls + overlap dedup check + ODBC pool reconnect timing)
.\core\LiveTrades\tests\sql_poller_test.exe

# Live tail against dbo.tbTradeBook (Ctrl+C to stop)
.\core\LiveTrades\tests\sql_poller_test.exe --polls 0 --interval-ms 50 --batch 256 --overlap 5

# SP-like query: role + user + filters + multi-column sort + cursor pages
.\core\LiveTrades\tests\sql_poller_test.exe --polls 1 --userrole BROKER --usercode BFJ047 `
  --filter SecurityType=OPTFUT --filter BuySellFlag=Buy `
  --sort TradePrice:DESC --limit 3 --pages 2 --show

# Case-insensitive Contains + multi-sort + print startCursor/endCursor
.\core\LiveTrades\tests\sql_poller_test.exe --polls 1 --filter ScripDesc~gold `
  --sort TradeQty:DESC,TradePrice:ASC --limit 5 --dir FORWARD --pages 2 --show

# Jump directly to a cursor (FORWARD or BACKWARD)
.\core\LiveTrades\tests\sql_poller_test.exe --polls 1 --filter ScripDesc~gold `
  --sort TradeQty:DESC,TradePrice:ASC --limit 5 --dir BACKWARD `
  --cursor "TradeQty=210,TradePrice=1545.5000,InId=242" --show

# Numeric comparison filter (quoted in PowerShell)
.\core\LiveTrades\tests\sql_poller_test.exe --polls 1 --filter "TradePrice>=100000" --limit 10 --show

# Spike / burst replay through SPSC using fetched real rows
.\core\LiveTrades\tests\sql_poller_test.exe --polls 1 --spike 100000 --rate 0        # max speed
.\core\LiveTrades\tests\sql_poller_test.exe --polls 1 --spike 100000 --rate 50000    # paced 50k/s
```

### CLI Flag Reference
| Group | Flags |
|---|---|
| **Poller** | `--env <path>`, `--polls <n>` (`0` = live tail), `--interval-ms <ms>`, `--batch <n>`, `--overlap <n>`, `--start-after <id>`, `--retries <n>` (default `3`), `--connect-timeout <s>` (default `8`), `--test-overlap`, `--test-pool` |
| **Spike** | `--spike <n>`, `--rate <trades/s>` (`0` = unthrottled) |
| **SP-like Query** | `--userrole` / `--role` (`ADMIN\|SUPERADMIN\|BROKER\|GROUP\|DEALER`), `--usercode` / `--user`, `--limit <n>`, `--dir FORWARD\|BACKWARD`, `--pages <n>`, `--sort Field:ASC\|DESC[,...]`, `--cursor "Field=val,..."`, `--show`, repeatable `--filter` (`=`, `!=`, `>=`, `<=`, `>`, `<`, `~` contains, `^` starts-with, `:NULL`, `:NOTNULL`) |

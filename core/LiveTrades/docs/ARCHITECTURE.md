# RMS LiveTrades — Production Architecture & Memory Management Guide

Design blueprint for `core/LiveTrades` inside the multi-module RMS platform (`LiveTrades`, `PositionSummary`, `RiskConsole`, Cold Writer, and API/WebSocket Gateway).

This document separates **what is built today** from the **target production design**, so engineering decisions stay grounded in the actual codebase.

Related docs:
- [README.md](../README.md) — build, test, benchmark, and CLI commands.
- [SOURCE_TABLES.md](./SOURCE_TABLES.md) — SQL table/SP mapping, 25-column `FieldId`/`nullMask` schema, enums, parity rules.
- [DATA_FLOW_EXAMPLE.md](./DATA_FLOW_EXAMPLE.md) — step-by-step trace of real Fitmind row `inID = 163`.
- [ENGINE_DEEP_DIVE.md](./ENGINE_DEEP_DIVE.md) — granular internals, benchmark outputs, and backlog.

---

## 1. Architectural Scope (Pre-Trade vs Post-Trade)

- **Inline *pre-trade* RMS** (fat-finger, kill-switch, pre-order margin check, **sub-µs to 5 µs p99.9**) must live in a dedicated, tiny, zero-alloc gate directly in front of order entry.
- **Post-trade / real-time monitoring RMS** (`LiveTrades`, `PositionSummary`, `RiskConsole`) sits **downstream** on an Aeron fan-out branch — it **never** blocks order entry.
- **SQL Server is cold-only:** startup recovery/config and async audit/archive mirrors. Never poll SQL for live market data or live trades in production.

---

## 2. Target End-to-End Multi-Engine Flow

```mermaid
flowchart LR
    subgraph Upstream["Upstream Sources"]
        OMS["OMS / Drop-Copy / Exchange Feed\n(prod live trades)"]
        MD["Exchange Feed Handler\n(live LTP / quotes)"]
        SQL["SQL Server (Friskit)\n(dev poller + startup/audit)"]
        UMS["UMS (IdentityServer)\n+ Config_DealerMap"]
    end

    subgraph Pre["Critical Path (Optional Separate Gate)"]
        GATE["Pre-Trade Risk Gate\n(zero-alloc limits, kill-switch)"]
    end

    subgraph Pub["Single Canonical Publishers"]
        TPUB["Trade Publisher\n(today: SqlTradePoller;\nprod: OMS/SBE adapter)"]
        MPUB["Market Data Publisher"]
        CPUB["Config / UMS Publisher"]
    end

    subgraph Bus["Aeron Bus (Traffic-Typed Streams, NOT Per-Dealer)"]
        S1["streamId 1001\nTrades (TradeEvent / SBE)"]
        S2["streamId 1002\nTicks (LTP / quotes)"]
        S3["streamId 1003\nConfig & DealerMap"]
        S4["streamId 1004\nMargin Overlays / Alerts"]
        ARC["Aeron Archive\n(records 1001 + 1003)"]
    end

    subgraph Engines["Independent Engines (1 Pinned Core Each)"]
        LT["LiveTrades Engine\n(blotter / GetAllTrades_V3)"]
        PS["PositionSummary Engine\n(O(1) position + MTM deltas)"]
        RC["RiskConsole Engine\n(limits & breach alerts)"]
        CW["Async Cold Writer\n(batch drain -> persistedInId)"]
    end

    subgraph Cold["Cold Storage"]
        CH["ClickHouse / Parquet\n(multi-month history)"]
    end

    subgraph Edge["Auth & UI Edge"]
        GW["API / WebSocket Gateway\n(JWT verify, RBAC scope,\n16-50 ms UI coalescing)"]
        UI["Browsers / Terminals"]
    end

    OMS --> GATE
    OMS --> TPUB
    SQL -.->|"dev bridge / catch-up"| TPUB
    MD --> MPUB
    UMS --> CPUB

    TPUB --> S1
    MPUB --> S2
    CPUB --> S3

    S1 --> ARC
    S3 --> ARC

    S1 --> LT & PS & RC & CW
    S2 --> PS & RC
    S3 --> LT & PS & RC & GW
    S4 --> PS & RC & GW
    RC --> S4

    CW -->|"bulk batch"| CH
    CW -.->|"optional mirror"| SQL

    LT & PS & RC --> GW
    CH -->|"historical / older cursor"| GW
    GW -->|"REST + WS"| UI
```

---

## 3. Aeron Bus Design (By Traffic Type, Never Per Entity)

Do **not** create one Aeron bus or stream per dealer, broker, or instrument. Even with thousands of dealers and 100k instruments, **4–5 streams** cover the whole RMS:

| `streamId` | Channel | Payload | Subscribers | Purpose |
|---:|---|---|---|---|
| **`1001`** | `aeron:ipc` *(or `239.255.1.1:50001` LAN)* | `TradeEvent` (480 B / SBE) | `LiveTrades`, `PositionSummary`, `RiskConsole`, Cold Writer, Archive | Single totally-ordered canonical trade stream |
| **`1002`** | `aeron:ipc` *(or `239.255.1.2:50002` LAN)* | LTP / Quote tick (~32–48 B) | `PositionSummary`, `RiskConsole` *(not `LiveTrades`)* | Isolated so tick bursts never delay/backpressure trades |
| **`1003`** | Trade/control channel | `Config_DealerMap`, UMS updates, `AssetParam`, FX, `FitiskRates` | All engines, Gateway, Archive | Versioned config so every module agrees on groups/roles |
| **`1004`** | Trade/control channel | `Margin_Summary`, `SpanMargin`, breach alerts | `PositionSummary`, `RiskConsole`, Gateway | Batch overlays & outbound alerts |
| **`1005`** *(opt.)* | Control channel | EOD reset, kill-switch, snapshot commands | All engines | Coordinated lifecycle commands |

**Key rules:**
1. **One `ExclusivePublication` per `(channel, streamId)`** → deterministic ordering across every screen.
2. **Same host vs LAN:** Use `aeron:ipc` (shared memory) when all modules run on one host; switch to `aeron:udp?endpoint=239.x.x.x:port|interface=<nic>` only when spanning multiple LAN machines.
3. **Never mix ticks and trades** on the same stream.
4. **Horizontal sharding only if > 1 core is saturated** (far past 5M trades/day): use a small fixed shard count (e.g., `hash(accountCode) % 8`, `streamId 1001..1008`) — still never per dealer.
5. **Slow-consumer protection:** Size term buffers generously, keep subscribers non-blocking, and use **Aeron Archive** so restarted modules replay `1001 + 1003` at wire speed without querying SQL Server.
6. **In-process SPSC (`ring/spsc_ring.hpp`):** Still used inside any process that needs to decouple two threads (e.g., ODBC poller → Engine, or Aeron reader → UI/export worker). When an engine polls Aeron directly on its pinned core, it can call `onTrade()` straight from the fragment handler and skip the extra SPSC hop.

---

## 4. UMS / RBAC Data Segregation & Security

Aeron is an internal, trusted server-to-server bus. **All user auth and data segregation sit at the API / WebSocket Gateway + Engine scope boundary:**

```text
Browser / Terminal  (Authorization: Bearer <UMS JWT>)
  └─► API / WS Gateway [verifies JWT via IdentityServer, ignores client-supplied role/userCode!]
        ├─► REST pull  ──► TradeQuery{ role = token.role, userCode = token.userCode } ──► Engine
        └─► WS push    ──► O(1) socket buckets:
                             adminSockets[]
                             byBrokerSockets[accountCode][]
                             byDealerSockets[userId][]
                             byGroupSockets[groupCode][]   (via Config_DealerMap)
```

| Auth Level | Engine Scope (`allowRole()`) | Lookup Structure |
|---|---|---|
| `Admin` / `SuperAdmin` | All rows (unscoped); UMS flags govern actions/exports/masking | `rows_` (`CandMode::All`) |
| `Broker` | `AccountCode == userCode` | `byBroker_[userCode]` |
| `Group` | `UserID ∈ Config_DealerMap[userCode]` | `groupDealersVec_` / `groupDealersSet_` |
| `Dealer` | `UserID == userCode` | `byDealer_[userCode]` |

**Non-negotiable rules:**
1. **Server-side authority only:** Always overwrite `role` / `userCode` from the verified UMS token (never trust client query params/body; log any `SuperAdmin` impersonation).
2. **Filters only narrow, never widen:** `query_service.cpp` keeps `roleCheck = true` even when switching candidate scans to a filter posting list.
3. **Live revocation:** Publish role/`Config_DealerMap` updates on `streamId 1003` with a monotonic version; engines call `setGroupDealers()` immediately and Gateway invalidates/re-buckets open WebSockets.
4. **Untrusted cursors:** `allowRole()` prevents cross-tenant leakage on tampered `seekCursor` values; HMAC-sign cursors at the Gateway so raw field values aren't exposed.
5. **UI frame coalescing:** Keep engines at microsecond speed, and let the **WS Gateway** coalesce browser pushes every **16–50 ms** during heavy bursts so browsers stay responsive (while human RTT stays dominated only by the user's ~10–80 ms internet ping).

---

## 5. Inside `core/LiveTrades` (Current Implementation)

| Path | Responsibility | Status |
|---|---|---|
| `types/types.hpp` | ID aliases (`StrId`, `DealerId`, `BrokerId`, `GroupId`, `ScripId`, `ExchId`), `Px4`, enums (`UserRole`, `OptType`, `FieldId`, `FilterOp`, `SortDir`), `FilterPred`, `SortKey`, `CursorValue`, `IntHash64`. | Built |
| `rows/rows.hpp` | Compact 25-column `TradeRow` (`120 B`), `TradeInput`, `nullMask` helpers, `getFieldI64()`. | Built |
| `rows/string_pool.hpp` | Append-only interner storing exact + ASCII-lowercased strings (`StrId 0 = ""`). | Built (needs unique-ID split) |
| `rows/events.hpp` | Canonical self-contained POD `TradeEvent` (`480 B`, raw SQL codes, `Px6` prices) + `EngineEvent` (`488 B`) + `px6ToPx4()`. | Built |
| `ring/spsc_ring.hpp` | Lock-free, cache-line-padded (`alignas(64)`) `SPSCRingBuffer<T, Capacity>` with bulk push/pop and heap-backed storage. | Built |
| `engine/engine.{hpp,cpp}` | Single-writer append-only store (`rows_`, `rowByInId_`, 4 posting lists, `groupDealersVec_/Set_`, `dateTimeMonotonic_` guard). | Built (needs sync + chunking) |
| `engine/query_service.{hpp,cpp}` | Typed `GetAllTrades_V3` execution: order normalization, filter/cursor compile, candidate selection, fast path, bounded-heap general path, `BACKWARD` flip. | Built (needs bsearch + bitsets) |
| `ingest/sql_poller.{hpp,cpp}` | Windows ODBC pooled-TCP poller (`SQL_CP_ONE_PER_HENV`), prepared `WHERE inID > ?`, batch fetch (`256`), `CodeMapper`, `tradeEventToInput()`. | Built (dev / catch-up bridge) |
| `CMakeLists.txt` | C++17 build; core `rms_live_trades`, optional `WIN32` `rms_live_trades_ingest`, optional `RMS_WITH_CLICKHOUSE` (`clickhouse-cpp v2.6.0`). | Built (no writer `.cpp` yet) |

### Today vs Target Production

| Area | Today (v1) | Production Target |
|---|---|---|
| Live ingest | Pooled-TCP ODBC poller (`dbo.tbTradeBook`) | Single OMS/feed publisher → Aeron `streamId 1001` |
| Event bus | In-process `SPSCRingBuffer<TradeEvent, 65536>` | Aeron IPC/UDP Mcast + Archive (SPSC kept for intra-process hops) |
| Concurrency | Unsynchronized single-writer `Engine` | Chunked non-reallocating vectors + atomic `publishedSize` (or batch RWLock / single-thread mux) |
| Hot-path allocs | `13 std::string`s/trade + `std::unordered_map` nodes | Zero-alloc: `string_view`/raw `char*`, flat open-addressing map, pre-allocated arenas |
| Eviction | None (append forever) | Daily EOD reset (or sealed `256k–512k` segments gated by `persistedInId`) |
| Cold path | None (`clickhouse-cpp` option wired in CMake) | Async batch Cold Writer (`179 M rows/s` drain) → ClickHouse / SQL bulk copy + API query router |
| Query speed | `BACKWARD` fast path O(N); non-indexed filters full scan | Binary search (`O(log N)`) + bitsets (`SecurityType`, `BuySellFlag`, `OptType`, `ExpiryDate`) |
| OS | Windows desktop (p99 OS jitter spikes) | Linux (`isolcpus`, `nohz_full`, `SCHED_FIFO`, hugepages, busy-spin) |

---

## 6. Memory Management Strategy

### 6.1 Current Footprint Breakdown (50 Lakh = 5M Rows, x64 MSVC)

| Component | Per Row | Total @ 5M Rows | Notes |
|---|---:|---:|---|
| `rows_` (`std::vector<TradeRow>`) | `120 B` | **~600 MB** | Fixed size for every row |
| 4 posting lists (`byDealer_`, `byBroker_`, `byExch_`, `byScrip_`) | `16 B` | **~80 MB** | `4 × uint32_t` |
| `rowByInId_` (`std::unordered_map`) + vector slack | `~67 B` | **~335 MB** | Heap node + bucket ptrs + 1.5× vector growth slack |
| **Subtotal (repeating strings — verified `203.38 B/row`)** | **~203 B** | **~1.02 GB** | Measured on Fitmind snapshot (17 unique strings) |
| Unique `TradeNum` + `OrderNum` in `StringPool` *(est.)* | `~220–430 B` | **+1.1 to +2.2 GB** | 3 copies (`strings_`, `lower_`, `toId_` key); >15 chars heap-allocates |
| **Realistic total (current code)** | **~425–635 B** | **~2.1 to ~3.2 GB** | Always call `eng.reserve(expected)` upfront |

### 6.2 Multi-Engine Total RAM on One Server (5M Trades/Day)
Only `LiveTrades` keeps every raw trade row — the rest hold tiny aggregates:

| Module | What Lives in RAM | Approx. RAM |
|---|---|---:|
| `LiveTrades` | All intraday trade rows (blotter) | **~1.0–3.2 GB** *(~1 GB after arena fix)* |
| `PositionSummary` | Aggregated `(dealer, broker, instr)` rows | **~10–100 MB** |
| `RiskConsole` | Per-dealer / broker / group limits & breaches | **< 20 MB** |
| Cold Writer | One flush batch (`5k–25k` rows) | **~5–15 MB** |
| UMS / `Config_DealerMap` (per engine) | Role/group membership sets | **< 5 MB each** |
| **Total (all engines combined)** | | **~1.5–3.5 GB** |

### 6.3 Six Production Memory Rules

1. **Pre-allocate everything upfront:**
   - Call `reserve(expectedRows)` on `rows_`, dedup map, and hot posting lists at startup so intraday `push_back()` never triggers `1.5×/2×` reallocation spikes or latency hiccups.
2. **Keep high-cardinality unique strings out of global `StringPool`:**
   - Store unique `TradeNum`, `OrderNum` in a **compact append-only byte arena** (1 copy, offset + length, no lowercased mirror, no `unordered_map` dedup node).
   - Reserve `StringPool` strictly for low-cardinality repeating columns (`ScripDesc`, `SecurityType`, `RefText`, `MemberCode`, `TerminalId`, `AlgoId`, `CtclId`).
   - **Impact:** slashes 5M-row RAM from **~2.1–3.2 GB → ~1.0–1.4 GB**.
3. **Eliminate hot-path heap allocations:**
   - Replace `std::unordered_map` (`rowByInId_`) with a **flat open-addressing hash map** (`~16–24 B/row` instead of `~50–67 B/row`) or a rolling recent-`inId` dedup ring when out-of-order window is bounded.
   - Replace `tradeEventToInput()`'s 13 temporary `std::string`s with `std::string_view` / raw `const char*` (or integer IDs directly from the gateway).
   - Store `Px6` natively (avoid `Px6 → Px4` rounding) and `int32_t` for `mainTradeId`/`customId` (avoid `std::to_string`).
4. **Move to non-reallocating chunked vectors (slabs):**
   - Replace single flat `std::vector<TradeRow>` with fixed-size slabs (e.g., `256k` or `512k` rows each).
   - **Dual win:** (a) appending never moves old rows (lock-free readers stay safe with an atomic `publishedCount`), and (b) entire old slabs can be dropped cleanly without invalidating `rowIdx` values.
5. **Eviction policy (never erase individual rows!):**
   - **Option A — Daily EOD Reset (recommended for NSE/BSE/MCX):** Hold the entire intraday session in RAM. After close + confirmed cold write (`persistedInId == maxInId`), swap in a fresh `Engine` for the next day. Zero tombstones, zero fragmentation, predictable memory.
   - **Option B — Sealed-Segment Ring Eviction (for 24×7 or hard RAM caps):** When RAM > high-watermark or segment age > TTL, drop the oldest sealed segment in **O(1)** (with its segment-local string arena & posting lists) **only if `segment.maxInId <= coldPersistedInId`**. Keep a `maxEvictedInId` watermark (+ small bloom filter) so late duplicate replays are rejected.
   - **Never** cache arbitrary `TradeQuery` result sets inside `Engine`; put only a short-TTL LRU cache (e.g., 2–5 s) in the **API layer** if identical heavy historical queries repeat.
6. **OS-level memory hygiene (Linux prod):**
   - Enable **2 MB hugepages** (cuts TLB misses across multi-GB blotter scans) and `mlockall(MCL_CURRENT | MCL_FUTURE)` (zero page-fault stalls during market hours).

---

## 7. Cold Path, Durability & Crash Recovery

1. **Async Cold Writer (separate thread/process):**
   - Drains `rows_[flushedIdx .. snapshotSize)` sequentially (**179.2 M rows/s** measured read!).
   - Flushes batches of **5k–25k rows** (or every **250–1,000 ms**) to **ClickHouse** (`clickhouse-cpp`) or SQL Server bulk copy (`bcp_*` / TVP).
   - Advances atomic **`persistedInId`** **only after commit** (this watermark gates both crash recovery and eviction).
2. **Crash Recovery:**
   - **Primary:** Replay `Aeron Archive` (`streamId 1003` config → `streamId 1001` trades) from checkpoint at wire speed.
   - **Fallback:** Load `Config_DealerMap` + current-session rows from Cold Store over pooled TCP/ODBC, buffer live events during replay, and let `inId` dedup drop any overlap.
3. **Unified Hot + Cold Query Router (API Layer):**
   - Query within hot window (`dateTime >= hotMinDateTime`) → `Engine::queryTrades()`.
   - Older/multi-day queries → Cold Store (ClickHouse / `[Friskit].[GetAllTrades_V3]`).
   - Boundary-spanning pages → stitch using the exact same `orderBy` + `seekCursor`.

---

## 8. Concurrency & Reader/Writer Safety

`Engine` currently has **no internal locks** — calling `queryTrades()` concurrently with `onTrade()` is unsafe while containers reallocate. Pick one model before serving concurrent HTTP traffic:
1. **Single-threaded event loop:** Drain SPSC batch + execute queued queries on one thread (simplest, zero locks, moderate QPS).
2. **Batch RWLock (`std::shared_mutex`):** Writer commits batches under exclusive lock every 1–5 ms; HTTP readers hold shared lock.
3. **Lock-free chunked append (target HFT):** Fixed non-reallocating slabs + atomic `publishedCount` + immutable per-slab strings + atomic posting-list chunk links (zero reader blocking, zero write pauses).

---

## 9. Latency Budget (Measured vs Estimated)

| Stage | Latency | Basis |
|---|---|---|
| Remote Fitmind ODBC incremental poll | **11 – 34 ms** RTT *(+ poll interval)* | Measured |
| ODBC pooled reconnect *(cold: 732–1,438 ms)* | **5.5 – 8.8 ms** | Measured |
| `aeron:ipc` hop (Linux pinned cores) | **~0.5 – 3 µs** p50 · **~5 – 20 µs** p99 | *est.* |
| `aeron:udp` multicast hop (LAN, Linux) | **~10 – 40 µs** p50 · **~30 – 100 µs** p99 | *est.* |
| `SPSCRingBuffer<TradeEvent, 65536>` pure hop | **200 ns** p50 · **16.31 M/s** bulk-64 | Measured |
| `TradeEvent (480 B) → SPSC → tradeEventToInput → onTrade` | **700 ns** p50 e2e · **400 ns** p50 apply | Measured *(Win x64)* |
| `TradeRow (120 B)` pre-interned `→ SPSC → onTrade` | **400 ns** p50 e2e · **200 ns** p50 apply | Measured *(Win x64)* |
| `queryTrades()` page 1 (fast path, 500k–1M rows) | **0.4 – 0.6 µs** | Measured |
| `queryTrades()` `FWD` / `BWD` (1M rows) | `FWD` **3.5 µs** · `BWD` **7.6 ms** *(→ **~2–5 µs** w/ bsearch)* | Measured / *est.* |
| `queryTrades()` full sort / non-indexed filter (1M rows) | **11 – 60 ms** *(~55–300 ms @ 5M est.)* | Measured / *est.* |
| End-to-end UI WebSocket *(prod Aeron + Linux)* | **~0.05 – 0.5 ms server** + user's ISP ping *(~10–80 ms)* | *est.* |

> **Why Windows p99 spiked to `2.13 ms`:** desktop thread preemption while spinning. Isolated Linux cores (`isolcpus` + `SCHED_FIFO` + `nohz_full`) eliminate those stalls.

---

## 10. Implementation Roadmap

1. **P0 — Immediate fixes:** Binary search in `query_service.cpp` fast path; reader/writer sync (RWLock or chunked lock-free slabs); tolerate occasional out-of-order `dateTime` without permanently killing `dateTimeMonotonic_`.
2. **P1 — Memory & zero-alloc:** Move unique `TradeNum`/`OrderNum` to a byte arena; flat open-addressing dedup map; remove `13 std::string` allocs/trade; native `Px6` + `int32_t` `mainTradeId`/`customId`.
3. **P1 — Cold path & lifecycle:** ClickHouse async batch Cold Writer (`persistedInId` watermark) + EOD session reset (or sealed-segment eviction if 24×7) + API hot/cold router.
4. **P2 — Query scaling:** Bitsets/secondary indexes for `SecurityType`, `BuySellFlag`, `OptType`, `ExpiryDate`; align `TradeQuery::limit` header comment vs code.
5. **P2 — Aeron fan-out & production cutover:** Single publisher on `streamId 1001` (`TradeEvent`/SBE) + `streamId 1003` (`Config_DealerMap`/UMS) + Aeron Archive; Gateway with JWT auth + O(1) WS buckets + 16–50 ms UI coalescing; Linux core isolation; shadow reconciliation against `[Friskit].[GetAllTrades_V3]`.

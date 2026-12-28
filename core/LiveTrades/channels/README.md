# channels: live delivery layer for LiveTrades

Sits next to `engine/`, `rows/` and `types/` in `core/LiveTrades/`. C++14, namespace `rms::trades`,
same style as the engine. It **only reads** the engine (it holds a `const Engine&`): no engine file
is changed, and nothing here appends, edits or deletes a trade.

## What it does

The engine already stores trades, scopes them by role, filters, sorts and pages them
(`queryTrades`). This layer adds what the engine does not have:

1. Who is connected, and what they may see (token -> `Scope`).
2. Live push: when a new trade arrives, queue it for every connected user who may see it
   and whose filters match.
3. A safe handoff to the thread that sends to clients (one bounded queue per user).

## How it flows

```
ring buffer -> Engine::onTrade(...)            (lead's code, unchanged)
                    |
              hub.pump()                       new trades since last pump
                    |
        FanoutResolver: which channels get this trade?
           all | broker:{accountCode} | dealer:{userId} | group:{g} for each group of that dealer
                    |
        for each subscriber on those channels:
           already in its first page? skip      (row index < liveFromRow)
           user's filters match?      (LiveFilter)
           queue full?  -> cut off, flag overflowed
                    |
        Subscription queue (rowIdx)  ->  engine thread: SbeDeliveryQueue::encodePending()
                    |                                reads row + StringPool, creates owned bytes
                    v
        SBE frame queue (owned bytes)  ->  WebSocket I/O thread: send binary frame

client opens a view:  token -> Scope -> hub.subscribe() -> first page from Engine::queryTrades
client scrolls:       hub.page(sub, cursor)      scope and filters come from the subscription
```

## Files

| File | What it is, in plain words |
|---|---|
| `scope.hpp` | `Scope` = role + user code from the token. Turns it into one integer channel key. Admin and SuperAdmin share one channel (the engine treats both as "see everything"). |
| `fanout.hpp` | For one trade, lists the channels it belongs to. Keeps the dealer -> groups map the engine lacks. Mirrors `Engine::allowRole`. |
| `row_filter.hpp` | `LiveFilter`: "does this one new trade match the user's filters?" A copy of the engine's private filter rules, checked against the engine by a test. |
| `spsc_queue.hpp` | Fixed-size lock-free queue between two threads. Never allocates, never blocks. |
| `auth.hpp` | `TokenVerifier` interface (token -> `Scope`) plus a fixed-table version for dev and tests. Real JWT or session check goes behind the same interface. |
| `authenticated_channel_hub.hpp` | Verifies a token and overwrites any client-supplied scope before creating a subscription. |
| `subscription.hpp` | One open view of one client: its scope, filters, sort, first-page boundary, and its row-index queue. |
| `../transport/sbe_delivery_queue.hpp` | Encodes routed rows on the engine thread and hands owned immutable SBE bytes to a transport thread. |
| `../transport/websocket_sbe_sender.hpp` | Sends those SBE bytes as ordered WebSocket binary messages and retains a frame across sink backpressure. |
| `../transport/aeron_stream_id.hpp` | Maps a verified role scope to a stable Aeron stream ID. |
| `../transport/aeron_sbe_publisher.hpp` | Offers owned SBE frames to one Aeron publication; caller handles backpressure and retries. |
| `../transport/aeron_role_dispatcher.hpp` | Runs several active role scopes through the hub and SBE queues; retains backpressured frames and marks disconnected/overflowed scopes failed for resubscription. |
| `channel_hub.hpp/.cpp` | The coordinator: `subscribe`, `page`, `unsubscribe`, `pump`. |
| `tests/` | Scope/fan-out, row-filter parity, SPSC queue, channel hub, SBE delivery, authenticated scopes, Aeron stream mapping, and multi-scope dispatcher/backpressure tests. |
| `CMakeLists.txt` | Builds the layer and tests on its own, or via `add_subdirectory(channels)`. |

## Build

```
cmake -S channels -B build_channels
cmake --build build_channels --config Release
ctest --test-dir build_channels -C Release --output-on-failure
```
Optional: `-DLT_CHANNELS_SANITIZE=ON` (GCC/Clang). Plain g++ also works, like the engine's docs:
```
g++ -std=c++14 -O2 -Wall -Wextra -Wpedantic engine\engine.cpp engine\query_service.cpp channels\channel_hub.cpp channels\tests\test_channel_hub.cpp -o channels\tests\test_channel_hub.exe
```

## Dispatcher call pattern

```cpp
ChannelHub hub(engine);
AeronRoleChannelDispatcher output(engine, hub);
hub.setGroupDealers(g, dealers);              // mirror engine.setGroupDealers(...)
output.addAuthenticatedScope(token, verifier, publisher, 4096, registration);
...
engine.onTrade(input);                        // writer thread, after each trade/batch
output.pumpEngine();                          // hub routes, then SBE encodes every active scope
output.pumpTransport();                       // dedicated Aeron sender thread
```

The gateway shares one Aeron stream per verified role scope across that scope's users. Apply
per-user display filters in the trusted gateway, or register separate streams if those filters
must be enforced before data crosses the backend boundary.

## Threading rule

- Engine thread: `engine.onTrade`, dispatcher scope add/remove, `AeronRoleChannelDispatcher::pumpEngine`, and paging. Do not call `hub.pump()` separately when using the dispatcher.
- Aeron sender thread: `AeronRoleChannelDispatcher::pumpTransport()` only. The dispatcher retains a frame during backpressure and stops a failed scope on disconnect or hard offer error.
- WebSocket gateway, when present: `WebSocketSbeSender::pump()` on the session I/O thread. Its sink retains shared frame ownership until asynchronous writes finish.
- A subscription's row-index queue must have only one consumer. When using `SbeDeliveryQueue`, do not also call `Subscription::pop()` yourself.
- If serialization fails or the bounded SBE frame queue fills, the delivery queue enters a failed state. Stop sending on that subscription and resubscribe for a fresh snapshot; do not silently continue after a gap.

## Remaining integration work

1. **Snapshot cost.** `queryTrades` on a broad filter scans O(N). Running it on the engine thread
   delays ingest. May need a separate reader or a limit on who can run unfiltered queries.
2. **Group changes** must reach both `engine.setGroupDealers` and `hub.setGroupDealers`.

## Not built yet

Binding the trusted gateway and deployment configuration. `JwtHs256Verifier` is available as an
optional target; provide its HS256 secret from secure configuration and set issuer and audience
when the issuer defines them. Keep Aeron streams private to the backend and pass only verified
scopes into the dispatcher.

## Client note

Live trades arrive in arrival order, but pages are sorted by `DateTime DESC` (or the user's sort).
The client should insert a live trade only if it falls inside the rows it has loaded, otherwise
show "N new trades".

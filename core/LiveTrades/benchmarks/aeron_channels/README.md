# aeron_channels: benchmark for role channels over Aeron

Standalone (not inside the LiveTrades repo yet). It answers: if each role channel (all, broker,
dealer, group) is an Aeron stream and trades travel as SBE messages, what does it cost, and what
does it depend on?

```
engine row -> encode (SBE layout) -> offer to its channels -> Aeron media driver -> poll -> decode
                                       all | broker:{id} | dealer:{id} | group:{g}
```

## Files

| File | What it is |
|---|---|
| `src/bench_aeron.cpp` | The benchmark (two modes, below) |
| `src/stream_id.hpp` | (kind, code) -> Aeron stream id. A pure function, so publisher and subscribers agree with no registry. Needs code < 2^28. |
| `src/trade_codec.hpp` | Hand-written codec with the SBE wire layout (8-byte header, 72-byte block, 11 length-prefixed strings = 234 bytes with 10-char strings). Replace with sbe-tool output. |
| `schema/trade.xml` | The SBE schema that layout follows. Generate the real codec from it. |
| `src/histogram.hpp`, `src/spsc_queue.hpp` | Latency histogram (no dependencies) and the in-process queue used as a baseline. |
| `tests/test_support.cpp` | Codec round trip, bad input, forward compatibility, stream id uniqueness, histogram. Needs no Aeron. |
| `scripts/run_bench.sh` | Starts `aeronmd`, runs the benchmark, stops the driver. |

## Build

1. Build and install Aeron (C media driver + C++ client). Tested here with 1.54.4:
```
git clone --branch 1.54.4 https://github.com/real-logic/aeron.git
cmake -S aeron -B aeron/build -DCMAKE_BUILD_TYPE=Release -DBUILD_AERON_ARCHIVE_API=OFF -DAERON_TESTS=OFF -DAERON_UNIT_TESTS=OFF -DAERON_SYSTEM_TESTS=OFF -DAERON_BUILD_SAMPLES=OFF -DCMAKE_INSTALL_PREFIX=<aeron-install>
cmake --build aeron/build --config Release
cmake --install aeron/build --config Release
```
2. Build the benchmark:
```
cmake -S . -B build -DCMAKE_PREFIX_PATH=<aeron-install>          # Windows: add -DAERON_LINK_SHARED=ON
cmake --build build --config Release
ctest --test-dir build -C Release
```
Windows is not tested here (Linux only). On Windows use the shared client and keep `aeron.dll` next to the exe or on PATH.

## Run

Linux: `AERON_BIN=<aeron-install>/bin/aeronmd BENCH=./build/bench_aeron scripts/run_bench.sh --mode=cost`

Windows (two terminals): in the first, set `AERON_DIR=C:\aeron-bench`, `AERON_DIR_DELETE_ON_START=true`,
`AERON_THREADING_MODE=SHARED` (or DEDICATED if the machine has cores to spare) and
`AERON_IPC_TERM_BUFFER_LENGTH=262144`, then run `aeronmd.exe`. In the second:
`build\Release\bench_aeron.exe --dir=C:\aeron-bench --mode=cost`.

Options: `--mode=cost|threads  --channel=aeron:ipc  --brokers=50 --dealers=10 --groups=3  --watched=20
--messages=200000  --rate=100000 --seconds=5  --str=10  --pub_all=1  --pin=1  --idle=spin|yield`

- `cost`: one thread does publish then poll in turn. Gives ns of work per trade: encode, offers, poll, decode. Valid on any machine.
- `threads`: publisher and subscriber on separate threads at a fixed rate. Latency is measured from the **intended** send time, so a stalled publisher is not hidden (no coordinated omission). Use `--pin=1` on a machine with at least 4 free cores; results from a busy or small machine are noise.
- `--watched=N`: how many user channels (beyond "all") have a live subscriber.
- Try `--channel="aeron:udp?endpoint=localhost:40123"` for UDP on the same host (use `THREADING=DEDICATED`).

## What I measured (Linux sandbox, 1 CPU core, Aeron 1.54.4 IPC, GCC 13, 234-byte messages)

One thread, polling after every trade (the worst case for poll overhead). Waits for the media driver
to re-open a full stream window are excluded; they happen because the driver thread shares the single
core and should be near zero with a dedicated core.

| Setup | Offers/trade | Deliveries/trade | Total ns/trade | Publish step (mean) | Poll+decode step (mean) |
|---|---|---|---|---|---|
| 1 subscription (admin only), 64 channels | 1 | 1.00 | 99 | 25 | 54 |
| 21 subscriptions, 64 channels | 2 | 1.91 | 398 | 63 | 285 |
| 101 subscriptions, 561 channels | 1 | 1.67 | 1415 | 111 | 1291 |
| 21 subscriptions, publications on all 561 channels | 4 | 1.18 | 501 | 120 | 269 |
| 21 subscriptions, 564-byte messages | 2 | 1.91 | 436 | 70 | 282 |

Encoding alone is about 54 ns per trade. The in-process queue of row indexes (what `channels/` does
today) costs 4 to 10 ns per trade for the same routing.

## What this tells us

1. **Publishing is cheap.** About 25 to 30 ns per offer, and almost independent of message size (234 to 564 bytes added about 40 ns per trade). An offer to a channel nobody listens to returns NOT_CONNECTED and costs a similar amount, so publishing to idle channels is not a CPU problem.
2. **Subscribing is where the cost scales.** Each `Subscription::poll` call costs about 12 ns even when empty, so a loop over N subscriptions costs about 12 ns x N per cycle (1.3 us at 100). This is per poll cycle, not per message, but it is added to latency whenever the loop is idle-spinning. So: hold **one Subscription per channel, shared by all users on that channel**, never one per user; keep the polling thread's subscription count low (hundreds, not thousands) or shard them across threads.
3. **Create publications lazily.** Each publication allocates 3 term buffers (3 x `AERON_IPC_TERM_BUFFER_LENGTH`; the default is 64 MB, so 100 channels would be about 19 GB of mapped files). Create a channel's publication when its first subscriber appears, and set the term length deliberately.
4. **Aeron is 20 to 50 times the in-process cost** (about 100 to 400 ns vs 4 to 10 ns per trade) because of serialization, copying into a shared-memory log and the process boundary. That is the price of crossing processes or hosts, which an in-process queue cannot do.

## Limits of these numbers

- One core, one thread, Linux, IPC only. There is no cross-core cache transfer, no real UDP, and the driver shared the core. Trust the relative findings (1 to 4 above). For real latency run `--mode=threads --pin=1` on your hardware with a dedicated core per thread.
- The codec is hand-written to the SBE layout. Generated SBE code will differ slightly in speed.
- Routing (which channels a trade goes to) is precomputed here; its cost is measured separately in `channels/`.

## Real LiveTrades SBE over Aeron IPC

When configured with `-DLT_BUILD_AERON_BENCHMARK=ON`, CMake also builds
`live_trades_aeron_ipc`. Unlike `bench_aeron`, this smoke test uses the real `Engine`,
`ChannelHub`, and `sbe/trade_codec.hpp`:

`Engine::onTrade -> ChannelHub -> AeronRoleChannelDispatcher -> SBE -> Aeron IPC -> SBE decoder`

It seeds demo rows, subscribes to one role scope, and sends only row indices delivered by
`ChannelHub`. The consumer decodes owned `TradeInput` values and checks that every decoded
trade is authorized for the selected scope. The role/user-code arguments are test fixtures.
Production flow should verify a JWT at the trusted client gateway, derive the `Scope`, and keep
raw Aeron streams private to the backend. Ordinary Aeron role streams do not enforce per-user
JWT authorization.

From the repository root in WSL, after configuring and building with the Aeron SDK:

```bash
cmake -S . -B build-aeron-wsl -DCMAKE_BUILD_TYPE=Release \
  -DLT_BUILD_AERON_BENCHMARK=ON -DAERON_LINK_SHARED=ON \
  -Daeron_DIR="$HOME/src/aeron/cppbuild/Release"
cmake --build build-aeron-wsl -j2
AERON_BIN="$HOME/src/aeron/cppbuild/Release/binaries/aeronmd" \
  bash benchmarks/aeron_channels/scripts/run_ipc_demo.sh \
  --role=broker --user-code=42 --messages=100
```

Supported demo scopes: `admin`, `superadmin`, `broker`, `dealer`, and `group`. The fixture
contains brokers 42/43, dealers 100/101/102, and group 7 with dealers 100 and 101. Defaults
are `--role=broker --user-code=42`. Use `--role=dealer --user-code=100`, for example, to
exercise dealer filtering.

This is an end-to-end transport prototype. The sample producer and consumer run in one process
to make a deterministic local IPC test; a production gateway should verify JWTs, register role
scopes with the dispatcher, and keep raw Aeron access on the trusted backend.

For the real multi-scope check, use `live_trades_aeron_multi_role`. It creates admin, broker 42,
dealer 100, and group 7 publications and subscriptions together, then checks every decoded SBE
trade against that scope. Run it through the same driver script by overriding `APP`:

```bash
AERON_BIN="$HOME/src/aeron/cppbuild/Release/binaries/aeronmd" \
APP=./build-aeron-wsl/benchmarks/aeron_channels/live_trades_aeron_multi_role \
  bash benchmarks/aeron_channels/scripts/run_ipc_demo.sh --messages=100
```

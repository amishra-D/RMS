# LiveTrades SBE wire codec

This directory contains a dependency-free C++14 encoder/decoder for the wire layout defined by
`../benchmarks/aeron_channels/schema/trade.xml`.

## Direction

- Producer: engine `TradeRow` + engine `StringPool` -> `encodeTrade(row, pool, buffer, capacity, written)` -> publish exactly `written` bytes as one Aeron message.
- Consumer: Aeron fragment bytes -> `decodeTrade(buffer, length, TradeInput, &consumed)`. The decoded `TradeInput` owns all strings, so it does not refer to the Aeron fragment buffer after decoding.

The encoder has a direct `TradeRow` overload. It resolves the 11 `StrId` string fields directly from `StringPool` and avoids constructing a temporary `TradeInput`. The producer must call it only while the row and pool are safely readable. `transport/sbe_delivery_queue.hpp` implements this rule: call `encodePending(engine)` on the engine writer thread, then let a transport thread drain owned immutable byte frames. Do not let a publisher thread read `Engine::row()` / `Engine::strings()` while ingestion can grow the underlying vectors.

## Wire contract

- Little-endian SBE message header: 8 bytes (`blockLength`, `templateId`, `schemaId`, `version`).
- `schemaId = 1`, `templateId = 1`, `version = 0`.
- Fixed block: 72 bytes.
- Eleven variable data fields, in schema order; each is a `uint32` byte length followed by UTF-8 bytes.
- `nullMask` is the engine's exact 25-column `FieldId` bitmask. It is transmitted as metadata and must be interpreted with the same `types/types.hpp` `FieldId` mapping.
- `StrikePrice` and `TradePrice` remain `Px4` integers scaled by 10^4; timestamps remain the engine's `int64` units. This codec does not reinterpret units.

## Minimal producer sketch

```cpp
const rms::trades::TradeRow& row = engine.row(rowIndex);
const rms::trades::StringPool& pool = engine.strings();
std::vector<uint8_t> bytes(rms::trades::sbe::encodedLength(row, pool));
size_t written = 0;
if (!rms::trades::sbe::encodeTrade(row, pool, bytes.data(), bytes.size(), written)) {
    // Handle serialization failure; do not publish a partial message.
}
// Publish bytes.data() .. bytes.data() + written using the configured Aeron publication.
```

## Scope / limitations

This is a hand-written codec following the repository's XML schema; the official SBE code generator is not integrated. The consumer-side decoder is transport-agnostic and can decode a complete Aeron fragment. The Aeron IPC demo uses the same SBE frame handoff as the reusable delivery queue. A production client/session service and real token verifier are still outside this workspace. The Aeron SDK is optional and is not required to build or test the codec or delivery queue.

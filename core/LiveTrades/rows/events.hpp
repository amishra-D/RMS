// core/LiveTrades/rows/events.hpp
#pragma once
#include <cstdint>
#include <type_traits>

namespace rms {
namespace trades {

enum class EventType : uint8_t {
  Trade    = 1,
  Shutdown = 2,
};

struct TradeEvent {
  // 8-byte fields (grouped first to avoid padding)
  int64_t  inId            = 0;   // unique identity + tiebreaker
  uint64_t seqNo           = 0;   // monotonic journal / Redpanda sequence number
  uint64_t exchangeTradeId = 0;   // exchange trade ID (Ophix t-cap parity)
  int64_t  sqlDateTime     = 0;   // parsed YYYYMMDDHHMMSS (or epoch ticks)
  int64_t  dateTime        = 0;   // default sort key
  int64_t  strikePrice     = 0;   // numeric(20,6) -> scaled x 10^6 (Px6)
  int64_t  tradePrice      = 0;   // numeric(20,6) -> scaled x 10^6 (Px6)
  uint64_t enqueueNs       = 0;   // optional latency trace timestamp

  // 4-byte fields
  uint32_t instrumentId = 0;      // canonical internal instrument ID (Ophix d-sym)
  int32_t  expiryDate   = 0;      // YYYYMMDD (0 = NULL)
  int32_t  tradeQty     = 0;
  int32_t  pendingQty   = 0;
  int32_t  mainTradeId  = 0;      // int in SQL
  int32_t  customId     = 0;      // nullable int in SQL
  uint32_t nullMask     = 0;      // bit i = FieldId::... (1 = SQL NULL)

  // 1-byte fields
  uint8_t  eventVersion = 1;      // schema version for forward compatibility
  uint8_t  optType      = 0;      // 0 = XX/None, 1 = CE, 2 = PE
  uint8_t  buySellFlag  = 0;      // 0 = Sell, 1 = Buy

  // Fixed string buffers (no std::string, no pointers -> trivially copyable)
  char tradeNum[48]     = {}; // nvarchar(80) in SQL; bump to [81] for zero truncation
  char orderNum[48]     = {}; // nvarchar(80) in SQL; bump to [81] for zero truncation
  char userId[21]       = {}; // nvarchar(20)
  char terminalId[21]   = {}; // nvarchar(20)
  char ctclId[21]       = {}; // nvarchar(20)
  char algoId[21]       = {}; // nvarchar(20)
  char accountCode[21]  = {}; // nvarchar(20)
  char memberCode[21]   = {}; // nvarchar(20)
  char scripCode[21]    = {}; // nvarchar(20)
  char exchange[21]     = {}; // nvarchar(20)
  char scripDesc[64]    = {}; // nvarchar(80) in SQL; bump to [81] for zero truncation
  char securityType[21] = {}; // nvarchar(20)
  char refText[51]      = {}; // nvarchar(50)
};


struct EngineEvent {
  EventType type = EventType::Trade;
  TradeEvent trade{};
};

// Converts lossless SQL numeric(20,6) price (Px6) to Px4 (x 10^4),
// rounding half-away-from-zero with pure integer math.
inline int64_t px6ToPx4(int64_t px6) {
  if (px6 >= 0) return (px6 + 50) / 100;
  return (px6 - 50) / 100;
}

static_assert(std::is_trivially_copyable<TradeEvent>::value,
              "TradeEvent must be trivially copyable");
static_assert(std::is_default_constructible<TradeEvent>::value,
              "TradeEvent must be default constructible");
static_assert(std::is_trivially_copyable<EngineEvent>::value,
              "EngineEvent must be trivially copyable");
static_assert(std::is_default_constructible<EngineEvent>::value,
              "EngineEvent must be default constructible");

} // namespace trades
} // namespace rms
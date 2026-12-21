#pragma once

#include "../ring/spsc_ring.hpp"
#include "../rows/events.hpp"
#include "../rows/rows.hpp"
#include "../types/types.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace rms {
namespace trades {

// Maps real SQL string codes (UserID, AccountCode, ScripCode, Exchange, GroupCode)
// to compact integer IDs required by Engine. ID 0 is reserved for empty/NULL.
// Owned exclusively by the consumer / Engine thread (no internal locks).
class CodeMapper {
public:
  uint32_t getOrAdd(const std::string& code) {
    if (code.empty()) return 0;
    auto it = toId_.find(code);
    if (it != toId_.end()) return it->second;
    const uint32_t id = static_cast<uint32_t>(names_.size());
    names_.push_back(code);
    toId_.emplace(names_.back(), id);
    return id;
  }

  uint32_t find(const std::string& code) const {
    auto it = toId_.find(code);
    return it != toId_.end() ? it->second : 0;
  }

  const std::string& name(uint32_t id) const {
    return id < names_.size() ? names_[id] : names_[0];
  }

  size_t size() const { return names_.size() - 1; }

private:
  std::vector<std::string>                  names_{""};
  std::unordered_map<std::string, uint32_t> toId_;
};

// Raw string-coded group -> dealers entry loaded from dbo.Config_DealerMap.
// Keeps SqlTradePoller decoupled from consumer-side CodeMapper instances.
struct RawGroupDealers {
  std::string              groupCode;
  std::vector<std::string> dealers;
};

// Converts a self-contained TradeEvent (raw SQL codes + Px6 prices) into
// Engine's TradeInput (integer IDs + Px4 prices) on the consumer thread.
inline TradeInput tradeEventToInput(const TradeEvent& ev,
                                    CodeMapper& dealers,
                                    CodeMapper& brokers,
                                    CodeMapper& exchanges,
                                    CodeMapper& scrips) {
  TradeInput in;
  in.inId         = ev.inId;
  in.sqlDateTime  = ev.sqlDateTime;
  in.dateTime     = ev.dateTime;
  in.nullMask     = ev.nullMask;
  in.optType      = ev.optType;
  in.buySellFlag  = ev.buySellFlag;
  in.expiryDate   = ev.expiryDate;
  in.strikePrice  = px6ToPx4(ev.strikePrice);
  in.tradePrice   = px6ToPx4(ev.tradePrice);
  in.tradeQty     = ev.tradeQty;
  in.pendingQty   = ev.pendingQty;

  in.userId       = (ev.nullMask & nullBit(FieldId::UserId))      ? 0 : dealers.getOrAdd(ev.userId);
  in.accountCode  = (ev.nullMask & nullBit(FieldId::AccountCode)) ? 0 : brokers.getOrAdd(ev.accountCode);
  in.scripCode    = (ev.nullMask & nullBit(FieldId::ScripCode))   ? 0 : scrips.getOrAdd(ev.scripCode);
  in.exchange     = (ev.nullMask & nullBit(FieldId::Exchange))    ? 0 : static_cast<ExchId>(exchanges.getOrAdd(ev.exchange));

  in.tradeNum     = ev.tradeNum;
  in.orderNum     = ev.orderNum;
  in.terminalId   = ev.terminalId;
  in.ctclId       = ev.ctclId;
  in.algoId       = ev.algoId;
  in.memberCode   = ev.memberCode;
  in.scripDesc    = ev.scripDesc;
  in.securityType = ev.securityType;
  in.refText      = ev.refText;

  if (!(ev.nullMask & nullBit(FieldId::MainTradeId))) {
    in.mainTradeId = std::to_string(ev.mainTradeId);
  }
  if (!(ev.nullMask & nullBit(FieldId::CustomId))) {
    in.customId = std::to_string(ev.customId);
  }
  return in;
}

struct SqlPollerConfig {
  std::string driver   = "ODBC Driver 17 for SQL Server";
  std::string server;
  std::string port     = "1433";
  std::string database;
  std::string username;
  std::string password;
  bool        trustServerCertificate = true;

  std::string tradeTable     = "dbo.tbTradeBook";
  std::string dealerMapTable = "dbo.Config_DealerMap";

  int64_t  startAfterInId  = 0;
  int64_t  safetyOverlap   = 0;    // re-read [lastInId - overlap, ...] (deduped by Engine)
  uint32_t pollIntervalMs  = 100;  // incremental poll cadence
  uint32_t connectTimeoutS = 15;
  uint32_t batchSize       = 256;  // ODBC SQL_ATTR_ROW_ARRAY_SIZE
  uint32_t maxReconnectMs  = 5000;
};

struct SqlPollerStats {
  std::atomic<uint64_t> connects{0};
  std::atomic<uint64_t> reconnects{0};
  std::atomic<uint64_t> pollsExecuted{0};
  std::atomic<uint64_t> rowsFetched{0};
  std::atomic<uint64_t> rowsEnqueued{0};
  std::atomic<uint64_t> pollErrors{0};
  std::atomic<uint64_t> fullSpins{0};
  std::atomic<int64_t>  lastInId{0};
  std::atomic<uint64_t> handshakeUs{0};
  std::atomic<uint64_t> lastPollUs{0};
  std::atomic<uint64_t> dealerMapLoadUs{0};
};

// Loads KEY=VALUE pairs from a .env file into SqlPollerConfig without logging secrets.
bool loadSqlConfigFromEnv(const std::string& envPath, SqlPollerConfig& cfg, std::string& errOut);

// Pure C++ ODBC incremental poller with persistent pooled TCP connection.
// Produces self-contained TradeEvent structs into an SPSCRingBuffer with zero
// shared mutable state between producer and consumer threads.
class SqlTradePoller {
public:
  explicit SqlTradePoller(const SqlPollerConfig& cfg);
  ~SqlTradePoller();

  SqlTradePoller(const SqlTradePoller&) = delete;
  SqlTradePoller& operator=(const SqlTradePoller&) = delete;

  // Opens (or reuses from ODBC pool) the persistent TCP connection and prepares the query.
  bool connect(std::string& errOut);
  void disconnect();
  bool isConnected() const { return connected_; }

  // Loads dbo.Config_DealerMap as raw string mappings over the persistent connection.
  bool loadGroupDealers(std::vector<RawGroupDealers>& out, std::string& errOut);

  // Executes one incremental poll (WHERE inID > ? ORDER BY inID ASC) and bulk-pushes
  // TradeEvent items into `ring`. Returns row count fetched, or -1 on error.
  template <std::size_t RingCap>
  int64_t pollOnce(SPSCRingBuffer<TradeEvent, RingCap>& ring,
                   std::atomic<bool>& stopFlag,
                   std::string& errOut) {
    std::vector<TradeEvent> batch;
    const int64_t fetched = pollBatch(batch, errOut);
    if (fetched < 0) return -1;

    const uint64_t ts = nowNs();
    for (TradeEvent& ev : batch) {
      ev.enqueueNs = ts;
    }

    std::size_t offset = 0;
    uint64_t spins = 0;
    while (offset < batch.size()) {
      const std::size_t pushed = ring.try_push_bulk(batch.data() + offset, batch.size() - offset);
      if (pushed > 0) {
        offset += pushed;
        stats_.rowsEnqueued.fetch_add(static_cast<uint64_t>(pushed), std::memory_order_relaxed);
      } else {
        if (stopFlag.load(std::memory_order_acquire)) {
          stats_.fullSpins.fetch_add(spins, std::memory_order_relaxed);
          return static_cast<int64_t>(offset);
        }
        ++spins;
        cpuPause();
      }
    }
    stats_.fullSpins.fetch_add(spins, std::memory_order_relaxed);
    return fetched;
  }

  // Runs connect + continuous incremental polling loop until stopFlag is set.
  // Handles reconnect with exponential backoff on TCP/ODBC link errors.
  template <std::size_t RingCap>
  void runLoop(SPSCRingBuffer<TradeEvent, RingCap>& ring,
               std::atomic<bool>& stopFlag,
               uint64_t maxPolls = 0) {
    uint32_t backoffMs = 200;
    uint64_t done = 0;
    while (!stopFlag.load(std::memory_order_acquire)) {
      if (!connected_) {
        std::string err;
        if (!connect(err)) {
          stats_.pollErrors.fetch_add(1, std::memory_order_relaxed);
          stats_.reconnects.fetch_add(1, std::memory_order_relaxed);
          sleepMsInterruptible(backoffMs, stopFlag);
          backoffMs = backoffMs * 2 < cfg_.maxReconnectMs ? backoffMs * 2 : cfg_.maxReconnectMs;
          continue;
        }
        backoffMs = 200;
      }

      std::string err;
      const int64_t n = pollOnce(ring, stopFlag, err);
      if (n < 0) {
        stats_.pollErrors.fetch_add(1, std::memory_order_relaxed);
        disconnect();
        stats_.reconnects.fetch_add(1, std::memory_order_relaxed);
        sleepMsInterruptible(backoffMs, stopFlag);
        backoffMs = backoffMs * 2 < cfg_.maxReconnectMs ? backoffMs * 2 : cfg_.maxReconnectMs;
        continue;
      }

      ++done;
      if (maxPolls > 0 && done >= maxPolls) break;
      if (n == 0 && cfg_.pollIntervalMs > 0) {
        sleepMsInterruptible(cfg_.pollIntervalMs, stopFlag);
      }
    }
  }

  void setStartAfterInId(int64_t inId);
  int64_t lastInId() const { return lastInId_; }
  const SqlPollerStats& stats() const { return stats_; }

  static uint64_t nowNs();

private:
  static void cpuPause();
  static void sleepMsInterruptible(uint32_t ms, std::atomic<bool>& stopFlag);

  int64_t pollBatch(std::vector<TradeEvent>& out, std::string& errOut);

  SqlPollerConfig cfg_;
  SqlPollerStats  stats_;

  int64_t lastInId_  = 0;
  bool    connected_ = false;

  struct Impl;
  Impl* impl_ = nullptr;
};

} // namespace trades
} // namespace rms

#include "clickhouse_writer.hpp"

#include <chrono>
#include <thread>

#ifdef RMS_HAS_CLICKHOUSE
#include <clickhouse/client.h>
#include <clickhouse/columns/date.h>
#include <clickhouse/columns/decimal.h>
#include <clickhouse/columns/lowcardinality.h>
#include <clickhouse/columns/nullable.h>
#include <clickhouse/columns/numeric.h>
#include <clickhouse/columns/string.h>
#include <memory>
#endif

namespace rms {
namespace trades {
namespace {

// Converts YYYYMMDDHHMMSS (or epoch ms/us fallback) to Unix days for ClickHouse Date.
uint16_t tradeDateDays(int64_t dt) {
  int y = 2026, m = 1, d = 1;
  if (dt >= 19700101000000LL && dt <= 21991231235959LL) {
    const int64_t ymd = dt / 1000000LL;
    y = static_cast<int>(ymd / 10000);
    m = static_cast<int>((ymd / 100) % 100);
    d = static_cast<int>(ymd % 100);
  }
  // Howard Hinnant civil-from-days inverse (exact Gregorian).
  y -= (m <= 2) ? 1 : 0;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153u * static_cast<unsigned>(m + (m > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(d) - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  const int64_t days = era * 146097LL + static_cast<int64_t>(doe) - 719468LL;
  return days > 0 ? static_cast<uint16_t>(days) : 0;
}

} // namespace

struct ClickHouseColdWriter::Impl {
#ifdef RMS_HAS_CLICKHOUSE
  std::unique_ptr<clickhouse::Client> client;
#endif
};

ClickHouseColdWriter::ClickHouseColdWriter(const ClickHouseConfig& cfg)
    : cfg_(cfg), impl_(new Impl()) {
  if (cfg_.batchSize < 1) cfg_.batchSize = 1000;
}

ClickHouseColdWriter::~ClickHouseColdWriter() {
  delete impl_;
  impl_ = nullptr;
}

bool ClickHouseColdWriter::isAvailable() const {
#ifdef RMS_HAS_CLICKHOUSE
  return true;
#else
  return false;
#endif
}

bool ClickHouseColdWriter::connect(std::string& errOut) {
#ifdef RMS_HAS_CLICKHOUSE
  try {
    clickhouse::ClientOptions opts;
    opts.SetHost(cfg_.host)
        .SetPort(cfg_.port)
        .SetDefaultDatabase(cfg_.database)
        .SetUser(cfg_.user)
        .SetPassword(cfg_.password);
    if (cfg_.useTls) {
      opts.SetSSLOptions(clickhouse::ClientOptions::SSLOptions());
    }
    impl_->client = std::make_unique<clickhouse::Client>(opts);
    impl_->client->Ping();
    connected_ = true;
    return true;
  } catch (const std::exception& ex) {
    errOut = std::string("ClickHouse connect failed: ") + ex.what();
    connected_ = false;
    return false;
  }
#else
  (void)errOut;
  errOut = "ClickHouse support disabled. Rebuild with -DRMS_WITH_CLICKHOUSE=ON";
  return false;
#endif
}

int64_t ClickHouseColdWriter::flushOnce(Engine& eng,
                                        const CodeMapper& dealers,
                                        const CodeMapper& brokers,
                                        const CodeMapper& exchanges,
                                        const CodeMapper& scrips,
                                        std::string& errOut) {
#ifdef RMS_HAS_CLICKHOUSE
  if (!connected_ || !impl_->client) {
    errOut = "ClickHouse client not connected";
    return -1;
  }
  const size_t avail = static_cast<size_t>(eng.publishedCount());
  if (flushedIdx_ >= avail) return 0;

  int64_t totalCommitted = 0;
  try {
    while (flushedIdx_ < avail) {
      const size_t end = (avail - flushedIdx_ < cfg_.batchSize)
                             ? avail
                             : (flushedIdx_ + cfg_.batchSize);

      auto cInId     = std::make_shared<clickhouse::ColumnInt64>();
      auto cSeqNo    = std::make_shared<clickhouse::ColumnUInt64>();
      auto cDate     = std::make_shared<clickhouse::ColumnDate>();
      auto cSqlDt    = std::make_shared<clickhouse::ColumnInt64>();
      auto cDt       = std::make_shared<clickhouse::ColumnInt64>();
      auto cTradeNum = std::make_shared<clickhouse::ColumnString>();
      auto cOrderNum = std::make_shared<clickhouse::ColumnString>();
      auto cMainId   = std::make_shared<clickhouse::ColumnInt32>();
      auto cCustomIdVals  = std::make_shared<clickhouse::ColumnInt32>();
      auto cCustomIdNulls = std::make_shared<clickhouse::ColumnUInt8>();
      auto cCustomId      = std::make_shared<clickhouse::ColumnNullable>(cCustomIdVals, cCustomIdNulls);
      auto cUser     = std::make_shared<clickhouse::ColumnString>();
      auto cAcct     = std::make_shared<clickhouse::ColumnString>();
      auto cTerm     = std::make_shared<clickhouse::ColumnString>();
      auto cCtcl     = std::make_shared<clickhouse::ColumnString>();
      auto cAlgo     = std::make_shared<clickhouse::ColumnString>();
      auto cMember   = std::make_shared<clickhouse::ColumnString>();
      auto cScrip    = std::make_shared<clickhouse::ColumnString>();
      auto cExch     = std::make_shared<clickhouse::ColumnString>();
      auto cOpt      = std::make_shared<clickhouse::ColumnUInt8>();
      auto cBs       = std::make_shared<clickhouse::ColumnUInt8>();
      auto cExp      = std::make_shared<clickhouse::ColumnInt32>();
      auto cStrike   = std::make_shared<clickhouse::ColumnDecimal>(18, 6);
      auto cDesc     = std::make_shared<clickhouse::ColumnString>();
      auto cSecType  = std::make_shared<clickhouse::ColumnString>();
      auto cQty      = std::make_shared<clickhouse::ColumnInt32>();
      auto cPend     = std::make_shared<clickhouse::ColumnInt32>();
      auto cPrice    = std::make_shared<clickhouse::ColumnDecimal>(18, 6);
      auto cRef      = std::make_shared<clickhouse::ColumnString>();
      auto cNull     = std::make_shared<clickhouse::ColumnUInt32>();

      int64_t batchMaxInId = stats_.persistedInId.load(std::memory_order_relaxed);
      for (size_t idx = flushedIdx_; idx < end; ++idx) {
        const TradeRow& r = eng.row(static_cast<uint32_t>(idx));
        if (r.inId > batchMaxInId) batchMaxInId = r.inId;

        cInId->Append(r.inId);
        cSeqNo->Append(r.seqNo);
        cDate->Append(tradeDateDays(r.dateTime));
        cSqlDt->Append(r.sqlDateTime);
        cDt->Append(r.dateTime);
        cTradeNum->Append(std::string(eng.resolveField(r, FieldId::TradeNum)));
        cOrderNum->Append(std::string(eng.resolveField(r, FieldId::OrderNum)));
        cMainId->Append(static_cast<int32_t>(std::atoi(eng.resolveString(r.mainTradeId).c_str())));
        if (isFieldNull(r, FieldId::CustomId)) {
          cCustomIdVals->Append(0);
          cCustomIdNulls->Append(1);
        } else {
          cCustomIdVals->Append(static_cast<int32_t>(std::atoi(eng.resolveString(r.customId).c_str())));
          cCustomIdNulls->Append(0);
        }
        cUser->Append(dealers.name(r.userId));
        cAcct->Append(brokers.name(r.accountCode));
        cTerm->Append(eng.resolveString(r.terminalId));
        cCtcl->Append(eng.resolveString(r.ctclId));
        cAlgo->Append(eng.resolveString(r.algoId));
        cMember->Append(eng.resolveString(r.memberCode));
        cScrip->Append(scrips.name(r.scripCode));
        cExch->Append(exchanges.name(r.exchange));
        cOpt->Append(r.optType);
        cBs->Append(r.buySellFlag);
        cExp->Append(r.expiryDate);
        cStrike->Append(static_cast<clickhouse::Int128>(r.strikePrice) * 100);
        cDesc->Append(eng.resolveString(r.scripDesc));
        cSecType->Append(eng.resolveString(r.securityType));
        cQty->Append(r.tradeQty);
        cPend->Append(r.pendingQty);
        cPrice->Append(static_cast<clickhouse::Int128>(r.tradePrice) * 100);
        cRef->Append(eng.resolveString(r.refText));
        cNull->Append(r.nullMask);
      }

      clickhouse::Block block;
      block.AppendColumn("in_id", cInId);
      block.AppendColumn("seq_no", cSeqNo);
      block.AppendColumn("trade_date", cDate);
      block.AppendColumn("sql_date_time", cSqlDt);
      block.AppendColumn("date_time", cDt);
      block.AppendColumn("trade_num", cTradeNum);
      block.AppendColumn("order_num", cOrderNum);
      block.AppendColumn("main_trade_id", cMainId);
      block.AppendColumn("custom_id", cCustomId);
      block.AppendColumn("user_id", cUser);
      block.AppendColumn("account_code", cAcct);
      block.AppendColumn("terminal_id", cTerm);
      block.AppendColumn("ctcl_id", cCtcl);
      block.AppendColumn("algo_id", cAlgo);
      block.AppendColumn("member_code", cMember);
      block.AppendColumn("scrip_code", cScrip);
      block.AppendColumn("exchange", cExch);
      block.AppendColumn("opt_type", cOpt);
      block.AppendColumn("buy_sell_flag", cBs);
      block.AppendColumn("expiry_date", cExp);
      block.AppendColumn("strike_price", cStrike);
      block.AppendColumn("scrip_description", cDesc);
      block.AppendColumn("security_type", cSecType);
      block.AppendColumn("trade_qty", cQty);
      block.AppendColumn("pending_qty", cPend);
      block.AppendColumn("trade_price", cPrice);
      block.AppendColumn("reference_text", cRef);
      block.AppendColumn("null_mask", cNull);

      impl_->client->Insert(cfg_.database + "." + cfg_.table, block);

      const uint64_t nRows = static_cast<uint64_t>(end - flushedIdx_);
      flushedIdx_ = end;
      totalCommitted += static_cast<int64_t>(nRows);

      stats_.batchesCommitted.fetch_add(1, std::memory_order_relaxed);
      stats_.rowsCommitted.fetch_add(nRows, std::memory_order_relaxed);
      stats_.persistedInId.store(batchMaxInId, std::memory_order_release);
      eng.setColdPersistedInId(batchMaxInId);
    }
    return totalCommitted;
  } catch (const std::exception& ex) {
    errOut = std::string("ClickHouse insert failed: ") + ex.what();
    stats_.writeErrors.fetch_add(1, std::memory_order_relaxed);
    return -1;
  }
#else
  (void)eng; (void)dealers; (void)brokers; (void)exchanges; (void)scrips;
  errOut = "ClickHouse support disabled. Rebuild with -DRMS_WITH_CLICKHOUSE=ON";
  return -1;
#endif
}

void ClickHouseColdWriter::runLoop(Engine& eng,
                                   const CodeMapper& dealers,
                                   const CodeMapper& brokers,
                                   const CodeMapper& exchanges,
                                   const CodeMapper& scrips,
                                   std::atomic<bool>& stopFlag) {
  while (!stopFlag.load(std::memory_order_acquire)) {
    std::string err;
    flushOnce(eng, dealers, brokers, exchanges, scrips, err);
    const uint32_t step = 50;
    uint32_t slept = 0;
    while (slept < cfg_.flushIntervalMs && !stopFlag.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(step));
      slept += step;
    }
  }
  // Final drain on graceful shutdown.
  std::string err;
  flushOnce(eng, dealers, brokers, exchanges, scrips, err);
}

} // namespace trades
} // namespace rms

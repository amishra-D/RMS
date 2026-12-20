#include "margin_store.hpp"

#include "../rows/calc.hpp"

namespace rms {

int32_t MarginOverlayStore::maxTradeDate(ExchId exch) const {
  const ExchId msExch = marginSummaryExch(exch);
  auto it = exchMaxTradeDate_.find(msExch);
  return it != exchMaxTradeDate_.end() ? it->second : 0;
}

void MarginOverlayStore::attachInitial(SummaryAgg& row) const {
  const EntityExchKey msKey{row.entityType, row.entity, marginSummaryExch(row.exch)};
  auto msIt = marginSummaryMap_.find(msKey);
  if (msIt != marginSummaryMap_.end()) {
    row.marginSummary = msIt->second;
  }
  const EntityExchKey spKey{row.entityType, row.entity, row.exch};
  auto spIt = spanMarginMap_.find(spKey);
  if (spIt != spanMarginMap_.end()) {
    row.spanMargin = spIt->second;
  }
}

void MarginOverlayStore::applyMarginSummary(const MarginSummaryEvt& evt,
                                            std::vector<SummaryAgg>& dealerSums,
                                            std::vector<SummaryAgg>& brokerSums) {
  const ExchId msExch = marginSummaryExch(evt.exch);
  auto& maxDate = exchMaxTradeDate_[msExch];
  const bool maxAdvanced = evt.tradeDate > maxDate;
  if (maxAdvanced) {
    maxDate = evt.tradeDate;
  }

  const EntityExchKey key{evt.entityType, evt.entity, msExch};
  MarginSummaryRec& cur = marginSummaryMap_[key];
  const bool isNewer = !cur.hasRow ||
                       evt.tradeDate > cur.tradeDate ||
                       (evt.tradeDate == cur.tradeDate && evt.snapshotId >= cur.snapshotId);
  if (!isNewer && !maxAdvanced) return;

  if (isNewer) {
    cur.hasRow           = true;
    cur.tradeDate        = evt.tradeDate;
    cur.snapshotId       = evt.snapshotId;
    cur.exposureMargin   = evt.exposureMargin;
    cur.totalReqMaint    = evt.totalReqMaint;
    cur.totalMargin      = evt.totalMargin;
    cur.t1ExposureMargin = evt.t1ExposureMargin;
    cur.t1TotalReqMaint  = evt.t1TotalReqMaint;
    cur.t1TotalMargin    = evt.t1TotalMargin;

    auto& target = (evt.entityType == EntityType::Dealer) ? dealerSums : brokerSums;
    for (SummaryAgg& s : target) {
      if (s.entity == evt.entity && marginSummaryExch(s.exch) == msExch) {
        s.marginSummary = cur;
        s.dirty = true;
      }
    }
  }

  if (maxAdvanced) {
    for (SummaryAgg& s : dealerSums) {
      if (marginSummaryExch(s.exch) == msExch) s.dirty = true;
    }
    for (SummaryAgg& s : brokerSums) {
      if (marginSummaryExch(s.exch) == msExch) s.dirty = true;
    }
  }
}

void MarginOverlayStore::replaceSpanSnapshot(const std::vector<SpanMarginEntry>& entries,
                                             std::vector<SummaryAgg>& dealerSums,
                                             std::vector<SummaryAgg>& brokerSums) {
  spanMarginMap_.clear();
  for (const SpanMarginEntry& e : entries) {
    const EntityExchKey key{e.entityType, e.entity, e.exch};
    spanMarginMap_[key] += calc::clampNonNeg(e.totalReqInit);
  }
  for (SummaryAgg& s : dealerSums) {
    auto it = spanMarginMap_.find(EntityExchKey{EntityType::Dealer, s.entity, s.exch});
    s.spanMargin = (it != spanMarginMap_.end()) ? it->second : 0;
    s.dirty = true;
  }
  for (SummaryAgg& s : brokerSums) {
    auto it = spanMarginMap_.find(EntityExchKey{EntityType::Broker, s.entity, s.exch});
    s.spanMargin = (it != spanMarginMap_.end()) ? it->second : 0;
    s.dirty = true;
  }
}

} // namespace rms

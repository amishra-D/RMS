#pragma once

#include "../rows/events.hpp"
#include "../rows/rows.hpp"
#include "../types/types.hpp"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace rms {

// Owns external margin overlays joined without Currency in SQL:
//   - Margin.Margin_Summary (with global per-exchange MaxTradeDate gate)
//   - Trans_SpanMargin (used by NSEEQ)
// Preserves overlays arriving before a position exists.
class MarginOverlayStore {
public:
  int32_t maxTradeDate(ExchId exch) const;

  // Attaches any pre-arrived overlays to a newly created SummaryAgg row.
  void attachInitial(SummaryAgg& row) const;

  // Updates Margin.Margin_Summary + global MaxTradeDate and syncs matching rows.
  void applyMarginSummary(const MarginSummaryEvt& evt,
                          std::vector<SummaryAgg>& dealerSums,
                          std::vector<SummaryAgg>& brokerSums);

  // Replaces Trans_SpanMargin snapshot and syncs all SummaryAgg rows.
  void replaceSpanSnapshot(const std::vector<SpanMarginEntry>& entries,
                           std::vector<SummaryAgg>& dealerSums,
                           std::vector<SummaryAgg>& brokerSums);

private:
  std::unordered_map<ExchId, int32_t>                          exchMaxTradeDate_;
  std::unordered_map<EntityExchKey, MarginSummaryRec, KeyHash> marginSummaryMap_;
  std::unordered_map<EntityExchKey, Cents, KeyHash>            spanMarginMap_;
};

} // namespace rms

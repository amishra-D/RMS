#include "engine.hpp"

namespace rms {

void Engine::publishSummarySnapshots(std::vector<SummaryRowView>& brokerOut,
                                     std::vector<SummaryRowView>& dealerOut) const {
  brokerOut.clear();
  brokerOut.reserve(brokerSum_.size());
  for (size_t i = 0; i < brokerSum_.size(); ++i) {
    if (!brokerSumHasPos_[i]) continue;
    const SummaryAgg& s = brokerSum_[i];
    brokerOut.push_back(calc::computeSummaryView(s, margins_.maxTradeDate(s.exch), cfg_));
  }

  dealerOut.clear();
  dealerOut.reserve(dealerSum_.size());
  for (size_t i = 0; i < dealerSum_.size(); ++i) {
    if (!dealerSumHasPos_[i]) continue;
    const SummaryAgg& s = dealerSum_[i];
    dealerOut.push_back(calc::computeSummaryView(s, margins_.maxTradeDate(s.exch), cfg_));
  }
}

void Engine::buildPositionSnapshots(EntityType entityType,
                                    std::vector<PositionSnapshot>& out) const {
  const auto& vec = (entityType == EntityType::Dealer) ? dealerPos_ : brokerPos_;
  out.clear();
  out.reserve(vec.size());
  for (const AggRow& row : vec) {
    out.push_back(calc::makePositionSnapshot(row, instr_[row.instr]));
  }
}

void Engine::querySummary(const SummaryQuery& q,
                          std::vector<SummaryRowView>& outRows,
                          SummaryTotals& outTotals) const {
  outRows.clear();
  outTotals = SummaryTotals{};

  const bool       isBrokerView = (q.userType == EntityType::Broker);
  const RoleFilter filter       = roles_.resolve(q.role, q.userCode, q.userType);
  if (filter.mode == RoleFilter::Mode::None) return;

  const auto& vec    = isBrokerView ? brokerSum_       : dealerSum_;
  const auto& hasPos = isBrokerView ? brokerSumHasPos_ : dealerSumHasPos_;

  for (size_t i = 0; i < vec.size(); ++i) {
    if (!hasPos[i]) continue;
    const SummaryAgg& s = vec[i];
    if (!matchesSegment(s.exch, q.segment)) continue;
    if (!filter.allows(s.entity, isBrokerView)) continue;

    SummaryRowView view = calc::computeSummaryView(s, margins_.maxTradeDate(s.exch), cfg_);
    calc::addToTotals(outTotals, view);
    outRows.push_back(view);
  }
}

} // namespace rms

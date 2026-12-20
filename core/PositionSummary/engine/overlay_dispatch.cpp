#include "engine.hpp"

namespace rms {

void Engine::onMarginSummary(const MarginSummaryEvt& evt) {
  margins_.applyMarginSummary(evt, dealerSum_, brokerSum_);
}

void Engine::onSpanMarginSnapshot(const std::vector<SpanMarginEntry>& entries) {
  margins_.replaceSpanSnapshot(entries, dealerSum_, brokerSum_);
}

void Engine::onEqExpMarginSnapshot(const std::vector<EqExpMarginEvt>& entries) {
  for (SummaryAgg& s : dealerSum_) { s.eqExp = EqExpMarginRec{}; s.dirty = true; }
  for (SummaryAgg& s : brokerSum_) { s.eqExp = EqExpMarginRec{}; s.dirty = true; }

  for (const EqExpMarginEvt& e : entries) {
    const uint32_t idx = getOrCreateSum(e.entityType, e.entity, e.exch, e.currency, false);
    SummaryAgg& s = (e.entityType == EntityType::Dealer) ? dealerSum_[idx] : brokerSum_[idx];
    s.eqExp.exposure    += e.exposure;
    s.eqExp.expMargin   += e.expMargin;
    s.eqExp.expMarginT1 += e.expMarginT1;
    s.dirty = true;
  }
}

void Engine::onDeposit(const DepositEvt& evt) {
  const uint32_t idx = getOrCreateSum(evt.entityType, evt.entity, evt.exch, evt.currency, false);
  SummaryAgg& s = (evt.entityType == EntityType::Dealer) ? dealerSum_[idx] : brokerSum_[idx];
  s.deposits.ledgerBalance   = evt.ledgerBalance;
  s.deposits.marginDeposits  = evt.marginDeposits;
  s.deposits.collateralValue = evt.collateralValue;
  s.dirty = true;
}

void Engine::onDepositsSnapshot(const std::vector<DepositEvt>& entries) {
  for (SummaryAgg& s : dealerSum_) { s.deposits = DepositRec{}; s.dirty = true; }
  for (SummaryAgg& s : brokerSum_) { s.deposits = DepositRec{}; s.dirty = true; }

  for (const DepositEvt& e : entries) {
    const uint32_t idx = getOrCreateSum(e.entityType, e.entity, e.exch, e.currency, false);
    SummaryAgg& s = (e.entityType == EntityType::Dealer) ? dealerSum_[idx] : brokerSum_[idx];
    s.deposits.ledgerBalance   += e.ledgerBalance;
    s.deposits.marginDeposits  += e.marginDeposits;
    s.deposits.collateralValue += e.collateralValue;
    s.dirty = true;
  }
}

} // namespace rms

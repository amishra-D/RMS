#include "engine.hpp"

namespace rms {

Engine::Engine(const CalcConfig& cfg) : cfg_(cfg) {}

InstrId Engine::registerInstrument(const Instrument& instr) {
  const InstrId id = static_cast<InstrId>(instr_.size());
  instr_.push_back(instr);
  instr_.back().dirty = false;
  instr_.back().bases.clear();
  ensureFx(instr.currency);
  return id;
}

void Engine::setCalcConfig(const CalcConfig& cfg) { cfg_ = cfg; }
void Engine::setFitiskRates(const FitiskRates& rates) { cfg_.rates = rates; }

void Engine::setAssetMultiplier(InstrId instr, int64_t multiplier, int64_t timestamp) {
  if (instr >= instr_.size()) return;
  Instrument& in = instr_[instr];
  if (in.multiplier == multiplier) return;
  in.multiplier = multiplier;
  for (uint32_t id : in.bases) {
    refreshPrice(id, timestamp);
  }
}

void Engine::setGroupDealers(GroupId groupId, const std::vector<DealerId>& dealers) {
  roles_.setGroupDealers(groupId, dealers);
}

int32_t Engine::exchangeMaxTradeDate(ExchId exch) const {
  return margins_.maxTradeDate(exch);
}

void Engine::reserve(size_t baseCount, size_t posCount, size_t sumCount) {
  bases_.reserve(baseCount);
  baseIdx_.reserve(baseCount);
  dealerPos_.reserve(posCount);
  brokerPos_.reserve(posCount);
  dealerPosIdx_.reserve(posCount);
  brokerPosIdx_.reserve(posCount);
  dealerSum_.reserve(sumCount);
  brokerSum_.reserve(sumCount);
  dealerSumHasPos_.reserve(sumCount);
  brokerSumHasPos_.reserve(sumCount);
  dealerSumIdx_.reserve(sumCount);
  brokerSumIdx_.reserve(sumCount);
}

FxEntry& Engine::ensureFx(CurrencyId ccy) {
  if (fx_.size() <= static_cast<size_t>(ccy)) {
    fx_.resize(static_cast<size_t>(ccy) + 1);
  }
  return fx_[ccy];
}

uint32_t Engine::getOrCreatePos(EntityType type, uint32_t entity, InstrId instr) {
  auto& map = (type == EntityType::Dealer) ? dealerPosIdx_ : brokerPosIdx_;
  auto& vec = (type == EntityType::Dealer) ? dealerPos_    : brokerPos_;
  const PosKey key{entity, instr};
  auto it = map.find(key);
  if (it != map.end()) return it->second;

  const uint32_t idx = static_cast<uint32_t>(vec.size());
  AggRow row;
  row.entity = entity;
  row.instr  = instr;
  vec.push_back(row);
  map.emplace(key, idx);
  return idx;
}

uint32_t Engine::getOrCreateSum(EntityType type, uint32_t entity, ExchId exch,
                                CurrencyId ccy, bool markPosition) {
  auto& map    = (type == EntityType::Dealer) ? dealerSumIdx_    : brokerSumIdx_;
  auto& vec    = (type == EntityType::Dealer) ? dealerSum_       : brokerSum_;
  auto& hasPos = (type == EntityType::Dealer) ? dealerSumHasPos_ : brokerSumHasPos_;
  const SumKey key{entity, exch, ccy};
  auto it = map.find(key);
  if (it != map.end()) {
    if (markPosition) hasPos[it->second] = 1;
    return it->second;
  }

  const uint32_t idx = static_cast<uint32_t>(vec.size());
  SummaryAgg row;
  row.entityType = type;
  row.entity     = entity;
  row.exch       = exch;
  row.currency   = ccy;
  margins_.attachInitial(row);

  vec.push_back(row);
  hasPos.push_back(markPosition ? 1 : 0);
  map.emplace(key, idx);
  return idx;
}

uint32_t Engine::getOrCreateBase(DealerId dealer, BrokerId broker, InstrId instr) {
  const BaseKey key{dealer, broker, instr};
  auto it = baseIdx_.find(key);
  if (it != baseIdx_.end()) return it->second;

  const Instrument& in  = instr_[instr];
  const uint32_t    idx = static_cast<uint32_t>(bases_.size());

  BaseRow b;
  b.dealer    = dealer;
  b.broker    = broker;
  b.instr     = instr;
  b.dealerPos = getOrCreatePos(EntityType::Dealer, dealer, instr);
  b.brokerPos = getOrCreatePos(EntityType::Broker, broker, instr);
  b.dealerSum = getOrCreateSum(EntityType::Dealer, dealer, in.exch, in.currency, true);
  b.brokerSum = getOrCreateSum(EntityType::Broker, broker, in.exch, in.currency, true);

  bases_.push_back(b);
  baseIdx_.emplace(key, idx);
  instr_[instr].bases.push_back(idx);
  ensureFx(in.currency).bases.push_back(idx);
  return idx;
}

void Engine::applyTradeLeg(uint32_t baseIdx, bool isOpenPos, bool isBuy,
                           int32_t dQty, Val4 dVal4, int64_t ts) {
  BaseRow& b = bases_[baseIdx];
  int32_t dOQty = 0, dBQty = 0, dSQty = 0;
  Val4    dOVal = 0, dBVal = 0, dSVal = 0;

  if (isOpenPos) {
    if (isBuy) { b.oBQty += dQty; b.oBVal += dVal4; dOQty =  dQty; dOVal =  dVal4; }
    else       { b.oSQty += dQty; b.oSVal += dVal4; dOQty = -dQty; dOVal = -dVal4; }
  } else {
    if (isBuy) { b.bQty += dQty; b.bVal += dVal4; dBQty = dQty; dBVal = dVal4; }
    else       { b.sQty += dQty; b.sVal += dVal4; dSQty = dQty; dSVal = dVal4; }
  }

  const int32_t dNQty = dOQty + dBQty - dSQty;
  b.lastUpdateTime = ts;

  auto applyPos = [&](AggRow& r) {
    r.oQty += dOQty; r.bQty += dBQty; r.sQty += dSQty; r.nQty += dNQty;
    r.oVal += dOVal; r.bVal += dBVal; r.sVal += dSVal;
    r.lastUpdateTime = ts; r.dirty = true;
  };
  applyPos(dealerPos_[b.dealerPos]);
  applyPos(brokerPos_[b.brokerPos]);
}

void Engine::refreshPrice(uint32_t baseIdx, int64_t ts) {
  BaseRow&              b  = bases_[baseIdx];
  const Instrument&     in = instr_[b.instr];
  const calc::Derived   d  = calc::derive(b, in, fx_[in.currency].rate6);

  const Cents dMtm     = d.mtm     - b.lastMtm;
  const Cents dExp     = d.exp     - b.lastExp;
  const Cents dMtmBase = d.mtmBase - b.lastMtmBase;
  const Cents dExpBase = d.expBase - b.lastExpBase;
  if (dMtm == 0 && dExp == 0 && dMtmBase == 0 && dExpBase == 0) return;

  auto applyPos = [&](AggRow& r) {
    r.mtm += dMtm; r.exposure += dExp;
    r.mtmBase += dMtmBase; r.expBase += dExpBase;
    r.lastUpdateTime = ts; r.dirty = true;
  };
  auto applySum = [&](SummaryAgg& s) {
    s.mtm += dMtm; s.exposure += dExp;
    s.mtmBase += dMtmBase; s.expBase += dExpBase;
    s.lastUpdateTime = ts; s.dirty = true;
  };
  applyPos(dealerPos_[b.dealerPos]);
  applyPos(brokerPos_[b.brokerPos]);
  applySum(dealerSum_[b.dealerSum]);
  applySum(brokerSum_[b.brokerSum]);

  b.lastMtm = d.mtm; b.lastExp = d.exp;
  b.lastMtmBase = d.mtmBase; b.lastExpBase = d.expBase;
  b.lastUpdateTime = ts;
}

void Engine::refreshFxOnly(uint32_t baseIdx, int64_t ts) {
  BaseRow&    b       = bases_[baseIdx];
  const Rate6 fxRate  = fx_[instr_[b.instr].currency].rate6;
  const Cents mtmBase = applyRate(b.lastMtm, fxRate);
  const Cents expBase = applyRate(b.lastExp, fxRate);
  const Cents dMtmB   = mtmBase - b.lastMtmBase;
  const Cents dExpB   = expBase - b.lastExpBase;
  if (dMtmB == 0 && dExpB == 0) return;

  dealerPos_[b.dealerPos].mtmBase += dMtmB; dealerPos_[b.dealerPos].expBase += dExpB; dealerPos_[b.dealerPos].dirty = true;
  brokerPos_[b.brokerPos].mtmBase += dMtmB; brokerPos_[b.brokerPos].expBase += dExpB; brokerPos_[b.brokerPos].dirty = true;
  dealerSum_[b.dealerSum].mtmBase += dMtmB; dealerSum_[b.dealerSum].expBase += dExpB; dealerSum_[b.dealerSum].dirty = true;
  brokerSum_[b.brokerSum].mtmBase += dMtmB; brokerSum_[b.brokerSum].expBase += dExpB; brokerSum_[b.brokerSum].dirty = true;

  b.lastMtmBase = mtmBase; b.lastExpBase = expBase; b.lastUpdateTime = ts;
}

bool Engine::onTrade(const TradeEvt& t) {
  stats_.seqGaps += dedup_.trackSeq(t.sourceId, t.seqNo);

  uint32_t prevBaseIdx = kInvalidIdx;
  if (const auto* prev = dedup_.find(t.sourceId, t.tradeId)) {
    if (t.version <= prev->version) {
      stats_.duplicateTrades += 1;
      return false;
    }
    if (!prev->isCancel && prev->baseIdx != kInvalidIdx) {
      applyTradeLeg(prev->baseIdx, prev->isOpenPos, prev->isBuy,
                    -prev->qty, -prev->val4, t.timestamp);
      prevBaseIdx = prev->baseIdx;
    }
  }

  if (t.isCancel) {
    if (prevBaseIdx != kInvalidIdx) refreshPrice(prevBaseIdx, t.timestamp);
    dedup_.record(t.sourceId, t.tradeId, {t.version, true, false, true, prevBaseIdx, 0, 0});
    stats_.appliedTrades += 1;
    return true;
  }

  if (t.instr >= instr_.size()) return false;

  const uint32_t baseIdx = getOrCreateBase(t.dealer, t.broker, t.instr);
  if (prevBaseIdx != kInvalidIdx && prevBaseIdx != baseIdx) {
    refreshPrice(prevBaseIdx, t.timestamp);
  }

  const Val4 val4 = static_cast<Val4>(t.qty) * t.price4;
  applyTradeLeg(baseIdx, t.isOpenPos, t.isBuy, t.qty, val4, t.timestamp);
  refreshPrice(baseIdx, t.timestamp);
  roles_.recordTrade(t.dealer, t.broker);

  dedup_.record(t.sourceId, t.tradeId,
                {t.version, false, t.isOpenPos, t.isBuy, baseIdx, t.qty, val4});
  stats_.appliedTrades += 1;
  return true;
}

bool Engine::onTick(InstrId instr, Px4 ltp, int64_t timestamp) {
  if (instr >= instr_.size()) return false;
  Instrument& in = instr_[instr];
  if (in.ltp == ltp) {
    stats_.ticksSkipped += 1;
    return false;
  }
  in.ltp = ltp;
  stats_.ticksApplied += 1;

  if (cfg_.coalesceTicks) {
    if (!in.dirty) { in.dirty = true; dirtyInstrs_.push_back(instr); }
    return true;
  }
  for (uint32_t id : in.bases) refreshPrice(id, timestamp);
  return true;
}

bool Engine::onFxRate(CurrencyId currency, Rate6 rate6, int64_t timestamp) {
  FxEntry& fx = ensureFx(currency);
  if (fx.rate6 == rate6) return false;
  fx.rate6 = rate6;

  if (cfg_.coalesceTicks) {
    if (!fx.dirty) { fx.dirty = true; dirtyFx_.push_back(currency); }
    return true;
  }
  for (uint32_t id : fx.bases) refreshFxOnly(id, timestamp);
  return true;
}

void Engine::flushDirty() {
  for (InstrId instr : dirtyInstrs_) {
    Instrument& in = instr_[instr];
    in.dirty = false;
    for (uint32_t id : in.bases) refreshPrice(id, bases_[id].lastUpdateTime);
  }
  dirtyInstrs_.clear();

  for (CurrencyId ccy : dirtyFx_) {
    FxEntry& fx = fx_[ccy];
    fx.dirty = false;
    for (uint32_t id : fx.bases) refreshFxOnly(id, bases_[id].lastUpdateTime);
  }
  dirtyFx_.clear();
}

} // namespace rms

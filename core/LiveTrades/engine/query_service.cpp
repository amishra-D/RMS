#include "engine.hpp"

#include <algorithm>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace rms {
namespace trades {
namespace {

struct CompiledFilter {
  const FilterPred*           raw = nullptr;
  bool                        isStr = false;
  bool                        isArena = false;
  std::string                 strLower;
  std::vector<std::string>    inStrLower;
  std::unordered_set<int64_t> inI64Set;
  bool                        useI64Set = false;
};

struct CompiledCursorValue {
  FieldId     field = FieldId::InId;
  bool        isNull = false;
  bool        isStr = false;
  bool        isArena = false;
  int64_t     i64 = 0;
  std::string strLower;
};

std::string_view arenaView(const TradeRow& r, FieldId f, const ByteArena& arena) noexcept {
  return (f == FieldId::TradeNum) ? arena.get(r.tradeNum) : arena.get(r.orderNum);
}

std::vector<CompiledFilter> compileFilters(const std::vector<FilterPred>& filters) {
  std::vector<CompiledFilter> out;
  out.reserve(filters.size());
  for (const FilterPred& f : filters) {
    CompiledFilter cf;
    cf.raw     = &f;
    cf.isStr   = isStringField(f.field);
    cf.isArena = isArenaStringField(f.field);
    if (cf.isStr) {
      if (f.op == FilterOp::In) {
        cf.inStrLower.reserve(f.inStr.size());
        for (const std::string& s : f.inStr) {
          cf.inStrLower.push_back(StringPool::toLowerCopy(s));
        }
      } else {
        cf.strLower = StringPool::toLowerCopy(f.str);
      }
    } else if (f.op == FilterOp::In && f.inI64.size() > 8) {
      cf.useI64Set = true;
      cf.inI64Set.insert(f.inI64.begin(), f.inI64.end());
    }
    out.push_back(std::move(cf));
  }
  return out;
}

bool matchesFilter(const TradeRow& r,
                   const CompiledFilter& cf,
                   const StringPool& pool,
                   const ByteArena& arena) {
  const FilterPred& f = *cf.raw;
  const bool nullVal  = isFieldNull(r, f.field);

  if (f.op == FilterOp::IsNull)    return nullVal;
  if (f.op == FilterOp::IsNotNull) return !nullVal;
  if (nullVal)                     return false; // SQL semantics: NULL fails comparisons

  if (cf.isArena) {
    const std::string_view val = arenaView(r, f.field, arena);
    switch (f.op) {
      case FilterOp::Eq:         return equalsAsciiCI(val, cf.strLower);
      case FilterOp::Neq:        return !equalsAsciiCI(val, cf.strLower);
      case FilterOp::Gt:         return compareAsciiCI(val, cf.strLower) > 0;
      case FilterOp::Gte:        return compareAsciiCI(val, cf.strLower) >= 0;
      case FilterOp::Lt:         return compareAsciiCI(val, cf.strLower) < 0;
      case FilterOp::Lte:        return compareAsciiCI(val, cf.strLower) <= 0;
      case FilterOp::Contains:   return containsAsciiCI(val, cf.strLower);
      case FilterOp::StartsWith: return startsWithAsciiCI(val, cf.strLower);
      case FilterOp::In:
        for (const std::string& cand : cf.inStrLower) {
          if (equalsAsciiCI(val, cand)) return true;
        }
        return false;
      default:
        return false;
    }
  }

  if (cf.isStr) {
    const StrId sid = static_cast<StrId>(getFieldI64(r, f.field));
    const std::string& val = pool.getLower(sid);
    switch (f.op) {
      case FilterOp::Eq:         return val == cf.strLower;
      case FilterOp::Neq:        return val != cf.strLower;
      case FilterOp::Gt:         return val >  cf.strLower;
      case FilterOp::Gte:        return val >= cf.strLower;
      case FilterOp::Lt:         return val <  cf.strLower;
      case FilterOp::Lte:        return val <= cf.strLower;
      case FilterOp::Contains:   return val.find(cf.strLower) != std::string::npos;
      case FilterOp::StartsWith:
        return val.size() >= cf.strLower.size() &&
               val.compare(0, cf.strLower.size(), cf.strLower) == 0;
      case FilterOp::In:
        for (const std::string& cand : cf.inStrLower) {
          if (val == cand) return true;
        }
        return false;
      default:
        return false;
    }
  }

  const int64_t val = getFieldI64(r, f.field);
  switch (f.op) {
    case FilterOp::Eq:  return val == f.i64;
    case FilterOp::Neq: return val != f.i64;
    case FilterOp::Gt:  return val >  f.i64;
    case FilterOp::Gte: return val >= f.i64;
    case FilterOp::Lt:  return val <  f.i64;
    case FilterOp::Lte: return val <= f.i64;
    case FilterOp::In:
      if (cf.useI64Set) return cf.inI64Set.find(val) != cf.inI64Set.end();
      for (int64_t cand : f.inI64) {
        if (val == cand) return true;
      }
      return false;
    default:
      return false;
  }
}

bool matchesAllFilters(const TradeRow& r,
                       const std::vector<CompiledFilter>& filters,
                       const StringPool& pool,
                       const ByteArena& arena) {
  for (const CompiledFilter& cf : filters) {
    if (!matchesFilter(r, cf, pool, arena)) return false;
  }
  return true;
}

// SQL Server NULL ordering: NULL is strictly smaller than any non-NULL value.
int compareField(const TradeRow& a,
                 const TradeRow& b,
                 FieldId f,
                 const StringPool& pool,
                 const ByteArena& arena) {
  const bool aNull = isFieldNull(a, f);
  const bool bNull = isFieldNull(b, f);
  if (aNull || bNull) {
    if (aNull && bNull) return 0;
    return aNull ? -1 : 1;
  }
  if (isArenaStringField(f)) {
    return compareAsciiCI(arenaView(a, f, arena), arenaView(b, f, arena));
  }
  if (isStringField(f)) {
    const StrId sa = static_cast<StrId>(getFieldI64(a, f));
    const StrId sb = static_cast<StrId>(getFieldI64(b, f));
    if (sa == sb) return 0;
    return StringPool::compareCI(pool.getLower(sa), pool.getLower(sb));
  }
  const int64_t va = getFieldI64(a, f);
  const int64_t vb = getFieldI64(b, f);
  if (va < vb) return -1;
  if (va > vb) return 1;
  return 0;
}

int compareRowToCursorVal(const TradeRow& r,
                          const CompiledCursorValue& cv,
                          const StringPool& pool,
                          const ByteArena& arena) {
  const bool rNull = isFieldNull(r, cv.field);
  if (rNull || cv.isNull) {
    if (rNull && cv.isNull) return 0;
    return rNull ? -1 : 1;
  }
  if (cv.isArena) {
    return compareAsciiCI(arenaView(r, cv.field, arena), cv.strLower);
  }
  if (cv.isStr) {
    const StrId sr = static_cast<StrId>(getFieldI64(r, cv.field));
    return StringPool::compareCI(pool.getLower(sr), cv.strLower);
  }
  const int64_t vr = getFieldI64(r, cv.field);
  if (vr < cv.i64) return -1;
  if (vr > cv.i64) return 1;
  return 0;
}

// Returns < 0 if a comes BEFORE b in effectiveOrder, > 0 if AFTER, 0 if tied.
int compareRows(const TradeRow& a,
                const TradeRow& b,
                const std::vector<SortKey>& effectiveOrder,
                const StringPool& pool,
                const ByteArena& arena) {
  for (const SortKey& sk : effectiveOrder) {
    const int c = compareField(a, b, sk.field, pool, arena);
    if (c != 0) {
      return sk.dir == SortDir::Asc ? c : -c;
    }
  }
  return 0;
}

// Returns > 0 if row comes strictly AFTER cursor in effectiveOrder.
int compareRowToCursor(const TradeRow& r,
                       const std::vector<SortKey>& effectiveOrder,
                       const std::vector<CompiledCursorValue>& cursor,
                       const StringPool& pool,
                       const ByteArena& arena) {
  for (size_t i = 0; i < effectiveOrder.size(); ++i) {
    const int c = compareRowToCursorVal(r, cursor[i], pool, arena);
    if (c != 0) {
      return effectiveOrder[i].dir == SortDir::Asc ? c : -c;
    }
  }
  return 0;
}

std::vector<SortKey> normalizeOrderBy(const std::vector<SortKey>& requested) {
  std::vector<SortKey> out;
  if (requested.empty()) {
    out.push_back(SortKey{FieldId::DateTime, SortDir::Desc});
    out.push_back(SortKey{FieldId::InId, SortDir::Desc});
    return out;
  }
  out = requested;
  bool hasInId = false;
  for (const SortKey& sk : out) {
    if (sk.field == FieldId::InId) {
      hasInId = true;
      break;
    }
  }
  if (!hasInId) {
    out.push_back(SortKey{FieldId::InId, out.front().dir});
  }
  return out;
}

std::vector<SortKey> maybeFlipOrder(const std::vector<SortKey>& displayOrder, bool backward) {
  if (!backward) return displayOrder;
  std::vector<SortKey> flipped = displayOrder;
  for (SortKey& sk : flipped) {
    sk.dir = (sk.dir == SortDir::Asc) ? SortDir::Desc : SortDir::Asc;
  }
  return flipped;
}

std::vector<CompiledCursorValue> compileCursor(const std::vector<SortKey>& displayOrder,
                                               const std::vector<CursorValue>& raw,
                                               const StringPool& pool) {
  std::vector<CompiledCursorValue> out;
  out.reserve(displayOrder.size());
  for (size_t i = 0; i < displayOrder.size(); ++i) {
    const CursorValue& src = raw[i];
    CompiledCursorValue cc;
    cc.field   = displayOrder[i].field;
    cc.isNull  = src.isNull;
    cc.isStr   = isStringField(cc.field);
    cc.isArena = isArenaStringField(cc.field);
    cc.i64     = src.i64;
    if (cc.isStr && !cc.isNull) {
      if (!src.str.empty()) {
        cc.strLower = StringPool::toLowerCopy(src.str);
      } else if (!cc.isArena) {
        cc.strLower = pool.getLower(static_cast<StrId>(src.i64));
      }
    }
    out.push_back(std::move(cc));
  }
  return out;
}

std::vector<CursorValue> buildCursor(const TradeRow& r,
                                     const std::vector<SortKey>& displayOrder,
                                     const StringPool& pool,
                                     const ByteArena& arena) {
  std::vector<CursorValue> out;
  out.reserve(displayOrder.size());
  for (const SortKey& sk : displayOrder) {
    CursorValue cv;
    cv.field  = sk.field;
    cv.isNull = isFieldNull(r, sk.field);
    if (!cv.isNull) {
      if (isArenaStringField(sk.field)) {
        const std::string_view sv = arenaView(r, sk.field, arena);
        cv.str.assign(sv.data(), sv.size());
      } else {
        cv.i64 = getFieldI64(r, sk.field);
        if (isStringField(sk.field)) {
          cv.str = pool.get(static_cast<StrId>(cv.i64));
        }
      }
    }
    out.push_back(std::move(cv));
  }
  return out;
}

} // namespace

TradePage Engine::queryTrades(const TradeQuery& q) const {
  TradePage page;

  // Capture consistent snapshot watermark once at query entry.
  const uint32_t snapCount = publishedCount_.load(std::memory_order_acquire);
  page.asOfSeqNo = publishedSeqNo_.load(std::memory_order_acquire);
  const bool hasColdRows = coldPersistedInId_.load(std::memory_order_acquire) > 0;

  const int32_t limit = q.limit < 1 ? 100 : q.limit;
  const size_t  take  = static_cast<size_t>(limit) + 1;

  // Normalize orderBy (always ends with InId tiebreaker) and flip if BACKWARD.
  const std::vector<SortKey> displayOrder   = normalizeOrderBy(q.orderBy);
  const std::vector<SortKey> effectiveOrder = maybeFlipOrder(displayOrder, q.backward);

  const bool useCursor = q.hasCursor && q.seekCursor.size() == displayOrder.size();
  std::vector<CompiledCursorValue> compiledCursor;
  if (useCursor) {
    compiledCursor = compileCursor(displayOrder, q.seekCursor, pool_);
  }

  const std::vector<CompiledFilter> compiledFilters = compileFilters(q.filters);

  // Resolve role scope candidates.
  enum class CandMode : uint8_t { All, SingleList, MultiList, Empty };
  CandMode                            candMode      = CandMode::All;
  const PostingList*                  singleList    = nullptr;
  std::vector<const PostingList*>     multiLists;
  size_t                              estCandidates = static_cast<size_t>(snapCount);
  bool                                roleCheck     = false;
  const std::unordered_set<DealerId>* groupSet      = nullptr;

  if (snapCount == 0) {
    candMode = CandMode::Empty;
    estCandidates = 0;
  } else if (q.role == UserRole::Broker) {
    auto it = byBroker_.find(q.userCode);
    if (it == byBroker_.end() || it->second.empty()) {
      candMode = CandMode::Empty;
      estCandidates = 0;
    } else {
      candMode = CandMode::SingleList;
      singleList = &it->second;
      estCandidates = singleList->size();
    }
  } else if (q.role == UserRole::Dealer) {
    auto it = byDealer_.find(q.userCode);
    if (it == byDealer_.end() || it->second.empty()) {
      candMode = CandMode::Empty;
      estCandidates = 0;
    } else {
      candMode = CandMode::SingleList;
      singleList = &it->second;
      estCandidates = singleList->size();
    }
  } else if (q.role == UserRole::Group) {
    auto gv = groupDealersVec_.find(q.userCode);
    auto gs = groupDealersSet_.find(q.userCode);
    if (gv == groupDealersVec_.end() || gv->second.empty() || gs == groupDealersSet_.end()) {
      candMode = CandMode::Empty;
      estCandidates = 0;
    } else {
      groupSet = &gs->second;
      estCandidates = 0;
      for (DealerId d : gv->second) {
        auto it = byDealer_.find(d);
        if (it != byDealer_.end() && !it->second.empty()) {
          multiLists.push_back(&it->second);
          estCandidates += it->second.size();
        }
      }
      if (multiLists.empty()) {
        candMode = CandMode::Empty;
      } else if (multiLists.size() == 1) {
        candMode = CandMode::SingleList;
        singleList = multiLists[0];
      } else {
        candMode = CandMode::MultiList;
      }
    }
  }

  // If any equality filter points to a strictly smaller posting list, switch to it
  // (keeping roleCheck = true when role scoping still applies).
  if (candMode != CandMode::Empty) {
    const PostingList* bestFilterList = nullptr;
    for (const FilterPred& f : q.filters) {
      if (f.op != FilterOp::Eq) continue;
      const PostingList* candidate = nullptr;
      if (f.field == FieldId::UserId) {
        auto it = byDealer_.find(static_cast<DealerId>(f.i64));
        if (it == byDealer_.end()) { candMode = CandMode::Empty; estCandidates = 0; break; }
        candidate = &it->second;
      } else if (f.field == FieldId::AccountCode) {
        auto it = byBroker_.find(static_cast<BrokerId>(f.i64));
        if (it == byBroker_.end()) { candMode = CandMode::Empty; estCandidates = 0; break; }
        candidate = &it->second;
      } else if (f.field == FieldId::Exchange) {
        auto it = byExch_.find(static_cast<ExchId>(f.i64));
        if (it == byExch_.end()) { candMode = CandMode::Empty; estCandidates = 0; break; }
        candidate = &it->second;
      } else if (f.field == FieldId::ScripCode) {
        auto it = byScrip_.find(static_cast<ScripId>(f.i64));
        if (it == byScrip_.end()) { candMode = CandMode::Empty; estCandidates = 0; break; }
        candidate = &it->second;
      }
      if (candidate && candidate->size() < estCandidates) {
        bestFilterList = candidate;
        estCandidates  = candidate->size();
      }
    }
    if (candMode != CandMode::Empty && bestFilterList != nullptr) {
      const bool needsRole = (q.role == UserRole::Broker ||
                              q.role == UserRole::Dealer ||
                              q.role == UserRole::Group);
      candMode   = CandMode::SingleList;
      singleList = bestFilterList;
      roleCheck  = needsRole;
    }
  }

  // Empty candidate set fast exit (matches SQL flags verbatim).
  if (candMode == CandMode::Empty || estCandidates == 0) {
    if (q.backward) {
      page.hasPreviousPage = false;
      page.hasNextPage     = true;
    } else {
      page.hasNextPage     = false;
      page.hasPreviousPage = q.hasCursor;
      page.hasOlderInCold  = hasColdRows;
    }
    return page;
  }

  // Fast path: no filters, single contiguous/posting list, monotonic (dateTime, inId),
  // default sort (DateTime DESC, InId DESC) or its exact flip (ASC, ASC).
  // Uses O(log N) binary search when a cursor is supplied (fixes BACKWARD & deep pages).
  const bool isDefaultDesc =
      effectiveOrder.size() == 2 &&
      effectiveOrder[0].field == FieldId::DateTime &&
      effectiveOrder[0].dir   == SortDir::Desc &&
      effectiveOrder[1].field == FieldId::InId &&
      effectiveOrder[1].dir   == SortDir::Desc;
  const bool isDefaultAsc =
      effectiveOrder.size() == 2 &&
      effectiveOrder[0].field == FieldId::DateTime &&
      effectiveOrder[0].dir   == SortDir::Asc &&
      effectiveOrder[1].field == FieldId::InId &&
      effectiveOrder[1].dir   == SortDir::Asc;

  std::vector<uint32_t> picked;
  picked.reserve(take);

  if (dateTimeMonotonic_ && compiledFilters.empty() && !roleCheck &&
      (candMode == CandMode::All || candMode == CandMode::SingleList) &&
      (isDefaultDesc || isDefaultAsc)) {
    // Clamp posting list to the captured snapshot count.
    size_t n = (candMode == CandMode::All)
                   ? static_cast<size_t>(snapCount)
                   : singleList->size();
    if (candMode == CandMode::SingleList) {
      while (n > 0 && (*singleList)[n - 1] >= snapCount) {
        --n;
      }
    }
    page.totalRecords = static_cast<int64_t>(n);

    auto idxAt = [&](size_t pos) -> uint32_t {
      return (candMode == CandMode::All)
                 ? static_cast<uint32_t>(pos)
                 : (*singleList)[pos];
    };

    if (isDefaultDesc) {
      // Array is ascending by (dateTime, inId). In DESC order, rows strictly
      // after the cursor form a prefix [0 .. hi).
      size_t hi = n;
      if (useCursor) {
        size_t l = 0, r = n;
        while (l < r) {
          const size_t mid = l + (r - l) / 2;
          if (compareRowToCursor(row(idxAt(mid)), effectiveOrder, compiledCursor, pool_, arena_) > 0) {
            l = mid + 1;
          } else {
            r = mid;
          }
        }
        hi = l;
      }
      for (size_t k = hi; k > 0 && picked.size() < take; --k) {
        picked.push_back(idxAt(k - 1));
      }
    } else {
      // Array is ascending by (dateTime, inId). In ASC order (including BACKWARD
      // from DESC display order), rows strictly after cursor form suffix [lo .. n).
      size_t lo = 0;
      if (useCursor) {
        size_t l = 0, r = n;
        while (l < r) {
          const size_t mid = l + (r - l) / 2;
          if (compareRowToCursor(row(idxAt(mid)), effectiveOrder, compiledCursor, pool_, arena_) <= 0) {
            l = mid + 1;
          } else {
            r = mid;
          }
        }
        lo = l;
      }
      for (size_t k = lo; k < n && picked.size() < take; ++k) {
        picked.push_back(idxAt(k));
      }
    }
  } else {
    // General path: single pass over candidates.
    // Counts TotalRecords BEFORE cursor seek (exact GetAllTrades_V3 rule) and
    // keeps only the top (limit + 1) rows in a bounded heap: O(N log limit).
    auto better = [&](uint32_t a, uint32_t b) {
      return compareRows(row(a), row(b), effectiveOrder, pool_, arena_) < 0;
    };

    int64_t total = 0;
    auto consider = [&](uint32_t idx) {
      if (idx >= snapCount) return;
      const TradeRow& r = row(idx);
      if (roleCheck && !allowRole(r, q.role, q.userCode, groupSet)) return;
      if (!compiledFilters.empty() && !matchesAllFilters(r, compiledFilters, pool_, arena_)) return;
      ++total;
      if (useCursor && compareRowToCursor(r, effectiveOrder, compiledCursor, pool_, arena_) <= 0) return;

      if (picked.size() < take) {
        picked.push_back(idx);
        if (picked.size() == take) {
          std::make_heap(picked.begin(), picked.end(), better);
        }
      } else if (better(idx, picked.front())) {
        std::pop_heap(picked.begin(), picked.end(), better);
        picked.back() = idx;
        std::push_heap(picked.begin(), picked.end(), better);
      }
    };

    if (candMode == CandMode::All) {
      for (uint32_t idx = 0; idx < snapCount; ++idx) {
        consider(idx);
      }
    } else if (candMode == CandMode::SingleList) {
      for (uint32_t idx : *singleList) {
        consider(idx);
      }
    } else {
      for (const PostingList* list : multiLists) {
        for (uint32_t idx : *list) {
          consider(idx);
        }
      }
    }

    page.totalRecords = total;
    std::sort(picked.begin(), picked.end(), better);
  }

  // Trim the (limit + 1)th sentinel row to detect whether another page exists.
  const bool hasMore = picked.size() > static_cast<size_t>(limit);
  if (hasMore) {
    picked.pop_back();
  }

  // BACKWARD fetches in reversed order; flip back to display order.
  if (q.backward) {
    std::reverse(picked.begin(), picked.end());
    page.hasPreviousPage = hasMore;
    page.hasNextPage     = true;
  } else {
    page.hasNextPage     = hasMore;
    page.hasPreviousPage = q.hasCursor;
    page.hasOlderInCold  = hasColdRows && !hasMore;
  }

  if (!picked.empty()) {
    page.startCursor = buildCursor(row(picked.front()), displayOrder, pool_, arena_);
    page.endCursor   = buildCursor(row(picked.back()), displayOrder, pool_, arena_);
  }
  page.rowIndices = std::move(picked);
  return page;
}

} // namespace trades
} // namespace rms

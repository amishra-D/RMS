#pragma once

#include "../rows/rows.hpp"
#include "../rows/string_pool.hpp"
#include "../types/types.hpp"

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace rms {
namespace trades {

// Row-level filter used on LIVE trades: "does this one new trade match what the user asked for?"
//
// The engine's own filter code lives in an unnamed namespace inside query_service.cpp, so it
// cannot be called from here. This is a copy of the same rules (verified against the engine by
// tests/test_row_filter.cpp): all predicates ANDed, SQL NULL never matches a comparison, strings
// compared case-insensitively.
//
// Owns its own copy of every predicate, so it can live as long as a subscription does.
class LiveFilter {
public:
  LiveFilter() = default;

  explicit LiveFilter(const std::vector<FilterPred>& preds) {
    preds_.reserve(preds.size());
    for (const FilterPred& f : preds) {
      Pred p;
      p.field = f.field;
      p.op    = f.op;
      p.isStr = isStringField(f.field);
      p.i64   = f.i64;
      if (p.isStr) {
        if (f.op == FilterOp::In) {
          for (const std::string& s : f.inStr) p.inStrLower.push_back(StringPool::toLowerCopy(s));
        } else {
          p.strLower = StringPool::toLowerCopy(f.str);
        }
      } else if (f.op == FilterOp::In) {
        p.inI64 = f.inI64;
        if (f.inI64.size() > 8) {
          p.useSet = true;
          p.inSet.insert(f.inI64.begin(), f.inI64.end());
        }
      }
      preds_.push_back(std::move(p));
    }
  }

  bool empty() const { return preds_.empty(); }

  bool matches(const TradeRow& r, const StringPool& pool) const {
    for (const Pred& p : preds_) {
      if (!matchOne(r, p, pool)) return false;
    }
    return true;
  }

private:
  struct Pred {
    FieldId                     field  = FieldId::InId;
    FilterOp                    op     = FilterOp::Eq;
    bool                        isStr  = false;
    int64_t                     i64    = 0;
    std::vector<int64_t>        inI64;
    std::unordered_set<int64_t> inSet;
    bool                        useSet = false;
    std::string                 strLower;
    std::vector<std::string>    inStrLower;
  };

  static bool matchOne(const TradeRow& r, const Pred& p, const StringPool& pool) {
    const bool isNull = isFieldNull(r, p.field);
    if (p.op == FilterOp::IsNull)    return isNull;
    if (p.op == FilterOp::IsNotNull) return !isNull;
    if (isNull) return false;  // SQL: any comparison against NULL is not true

    const int64_t v = getFieldI64(r, p.field);

    if (p.isStr) {
      const std::string& sv = pool.getLower(static_cast<StrId>(v));
      switch (p.op) {
        case FilterOp::Eq:  return sv == p.strLower;
        case FilterOp::Neq: return sv != p.strLower;
        case FilterOp::Gt:  return sv >  p.strLower;
        case FilterOp::Gte: return sv >= p.strLower;
        case FilterOp::Lt:  return sv <  p.strLower;
        case FilterOp::Lte: return sv <= p.strLower;
        case FilterOp::Contains:   return sv.find(p.strLower) != std::string::npos;
        case FilterOp::StartsWith: return sv.size() >= p.strLower.size() &&
                                          sv.compare(0, p.strLower.size(), p.strLower) == 0;
        case FilterOp::In:
          for (const std::string& s : p.inStrLower) {
            if (sv == s) return true;
          }
          return false;
        default: return false;
      }
    }

    switch (p.op) {
      case FilterOp::Eq:  return v == p.i64;
      case FilterOp::Neq: return v != p.i64;
      case FilterOp::Gt:  return v >  p.i64;
      case FilterOp::Gte: return v >= p.i64;
      case FilterOp::Lt:  return v <  p.i64;
      case FilterOp::Lte: return v <= p.i64;
      case FilterOp::In:
        if (p.useSet) return p.inSet.find(v) != p.inSet.end();
        for (int64_t x : p.inI64) {
          if (v == x) return true;
        }
        return false;
      default: return false;
    }
  }

  std::vector<Pred> preds_;
};

} // namespace trades
} // namespace rms

#pragma once

#include "../types/types.hpp"

#include <cstdint>
#include <vector>

namespace rms {
namespace trades {

// Typed equivalent of [Friskit].[GetAllTrades_V3] parameters.
// The API layer builds filters, sort keys, and cursor values as structs
// instead of raw SQL fragments (@FilterClause / @SeekClause / @DynamicValues).
struct TradeQuery {
  UserRole                 role      = UserRole::Admin;
  uint32_t                 userCode  = 0;      // BrokerId / GroupId / DealerId depending on role
  int32_t                  limit     = 100;    // values < 1 default to 100
  bool                     backward  = false;  // false = FORWARD, true = BACKWARD
  bool                     hasCursor = false;

  std::vector<FilterPred>  filters;            // ANDed predicates (excludes cursor)
  std::vector<SortKey>     orderBy;            // defaults to DateTime DESC, InId DESC
  std::vector<CursorValue> seekCursor;         // matches orderBy columns 1:1
};

// Typed equivalent of both result sets from [Friskit].[GetAllTrades_V3].
// Hydrate rows and strings only for rowIndices (the current page).
struct TradePage {
  std::vector<uint32_t>    rowIndices;         // always in display (orderBy) order
  bool                     hasNextPage     = false;
  bool                     hasPreviousPage = false;
  bool                     hasOlderInCold  = false; // true when older rows exist in cold store
  uint64_t                 asOfSeqNo       = 0;     // Snapshot+Delta watermark for WS/terminal
  std::vector<CursorValue> startCursor;        // first row of page in display order
  std::vector<CursorValue> endCursor;          // last row of page in display order
  int64_t                  totalRecords    = 0;  // role + filters only (no cursor)
};

} // namespace trades
} // namespace rms

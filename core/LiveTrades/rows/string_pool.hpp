#pragma once

#include "../types/types.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>
#include <vector>

namespace rms {
namespace trades {

// Interns cold string columns (TradeNum, OrderNum, ScripDescription,
// ReferenceText, etc.) so TradeRow stays fixed-size and cache-friendly.
// ID 0 is permanently reserved for the empty string.
class StringPool {
public:
  StringPool() {
    strings_.push_back("");
    lower_.push_back("");
  }

  StrId intern(const std::string& s) {
    if (s.empty()) return kEmptyStrId;
    auto it = toId_.find(s);
    if (it != toId_.end()) return it->second;
    const StrId id = static_cast<StrId>(strings_.size());
    strings_.push_back(s);
    lower_.push_back(toLowerCopy(s));
    toId_.emplace(strings_.back(), id);
    return id;
  }

  StrId find(const std::string& s) const {
    if (s.empty()) return kEmptyStrId;
    auto it = toId_.find(s);
    return it != toId_.end() ? it->second : kInvalidIdx;
  }

  const std::string& get(StrId id) const {
    if (id < strings_.size()) return strings_[id];
    return strings_[0];
  }

  const std::string& getLower(StrId id) const {
    if (id < lower_.size()) return lower_[id];
    return lower_[0];
  }

  size_t size() const { return strings_.size(); }

  static std::string toLowerCopy(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
      out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
  }

  // Case-insensitive ASCII comparison matching SQL Server's default CI collation.
  static int compareCI(const std::string& aLower, const std::string& bLower) {
    if (aLower < bLower) return -1;
    if (aLower > bLower) return 1;
    return 0;
  }

private:
  std::vector<std::string>               strings_;
  std::vector<std::string>               lower_;
  std::unordered_map<std::string, StrId> toId_;
};

} // namespace trades
} // namespace rms

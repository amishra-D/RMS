#pragma once

#include "scope.hpp"

#include <string>
#include <unordered_map>

namespace rms {
namespace trades {

// Turns a login token into a Scope. The scope is the ONLY source of role and user code:
// nothing the client sends can widen what it sees.
class TokenVerifier {
public:
  virtual ~TokenVerifier() = default;
  // Returns false if the token is invalid or expired.
  virtual bool verify(const std::string& token, Scope& out) const = 0;
};

// Fixed token table for development and tests. The real verifier (JWT / session lookup)
// will implement the same interface.
class StaticTokenVerifier : public TokenVerifier {
public:
  void add(const std::string& token, const Scope& scope) { tokens_[token] = scope; }

  bool verify(const std::string& token, Scope& out) const override {
    auto it = tokens_.find(token);
    if (it == tokens_.end()) return false;
    out = it->second;
    return true;
  }

private:
  std::unordered_map<std::string, Scope> tokens_;
};

} // namespace trades
} // namespace rms

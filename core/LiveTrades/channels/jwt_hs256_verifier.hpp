#pragma once

#include "auth.hpp"

#include <cstdint>
#include <string>

namespace rms { namespace trades {

struct JwtHs256Options {
  std::string issuer;          // empty = do not constrain iss
  std::string audience;        // empty = do not constrain aud
  int64_t clockSkewSeconds = 0;
};

// Verifies compact JWTs signed with HS256. Expected payload claims:
//   {"role":"broker|dealer|group|admin|superadmin", "userCode":42, "exp":unix_seconds}
// userCode is required for broker/dealer/group and ignored for admin roles.
// Configure issuer/audience when the token issuer supplies those claims.
class JwtHs256Verifier : public TokenVerifier {
public:
  explicit JwtHs256Verifier(std::string secret, JwtHs256Options options = {});
  ~JwtHs256Verifier() override;

  JwtHs256Verifier(const JwtHs256Verifier&) = delete;
  JwtHs256Verifier& operator=(const JwtHs256Verifier&) = delete;

  bool verify(const std::string& token, Scope& out) const override;

private:
  std::string secret_;
  JwtHs256Options options_;
};

}} // namespace rms::trades

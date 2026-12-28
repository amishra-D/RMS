#include "jwt_hs256_verifier.hpp"

#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <limits>
#include <stdexcept>
#include <vector>

namespace rms { namespace trades {
namespace {

using Json = nlohmann::json;
constexpr size_t kMaxTokenBytes = 16 * 1024;
constexpr size_t kMaxDecodedSegmentBytes = 8 * 1024;

bool decodeBase64Url(const std::string& encoded, std::vector<uint8_t>& decoded) {
  decoded.clear();
  if (encoded.empty() || encoded.size() > kMaxTokenBytes || encoded.size() % 4 == 1) return false;

  std::string padded = encoded;
  for (char& c : padded) {
    if (c == '-') c = '+';
    else if (c == '_') c = '/';
    else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=')) return false;
  }
  const size_t firstPadding = padded.find('=');
  if (firstPadding != std::string::npos && firstPadding < padded.size() - 2) return false;
  while (padded.size() % 4 != 0) padded.push_back('=');

  std::vector<unsigned char> buffer((padded.size() / 4) * 3);
  const int n = EVP_DecodeBlock(buffer.data(),
                                reinterpret_cast<const unsigned char*>(padded.data()),
                                static_cast<int>(padded.size()));
  if (n < 0) return false;
  size_t actual = static_cast<size_t>(n);
  if (!padded.empty() && padded.back() == '=') --actual;
  if (padded.size() > 1 && padded[padded.size() - 2] == '=') --actual;
  if (actual > kMaxDecodedSegmentBytes) return false;
  decoded.assign(buffer.begin(), buffer.begin() + actual);
  return true;
}

bool getInteger(const Json& object, const char* key, int64_t& out, bool required) {
  const auto it = object.find(key);
  if (it == object.end()) return !required;
  if (!it->is_number_integer()) return false;
  if (it->is_number_unsigned()) {
    const uint64_t value = it->get<uint64_t>();
    if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
    out = static_cast<int64_t>(value);
  } else {
    out = it->get<int64_t>();
  }
  return true;
}

bool audienceMatches(const Json& claim, const std::string& expected) {
  if (claim.is_string()) return claim.get<std::string>() == expected;
  if (!claim.is_array()) return false;
  for (const Json& item : claim) {
    if (item.is_string() && item.get<std::string>() == expected) return true;
  }
  return false;
}

bool parseScope(const Json& claims, Scope& out) {
  const auto roleIt = claims.find("role");
  if (roleIt == claims.end() || !roleIt->is_string()) return false;
  std::string role = roleIt->get<std::string>();
  std::transform(role.begin(), role.end(), role.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });

  Scope candidate;
  if (role == "admin") candidate.role = UserRole::Admin;
  else if (role == "superadmin") candidate.role = UserRole::SuperAdmin;
  else if (role == "broker") candidate.role = UserRole::Broker;
  else if (role == "dealer") candidate.role = UserRole::Dealer;
  else if (role == "group") candidate.role = UserRole::Group;
  else return false;

  if (channelKindOf(candidate.role) != ChannelKind::All) {
    int64_t code = 0;
    if (!getInteger(claims, "userCode", code, true) || code < 0 ||
        static_cast<uint64_t>(code) > std::numeric_limits<uint32_t>::max()) return false;
    candidate.userCode = static_cast<uint32_t>(code);
  }
  out = candidate;
  return true;
}

} // namespace

JwtHs256Verifier::JwtHs256Verifier(std::string secret, JwtHs256Options options)
    : secret_(std::move(secret)), options_(std::move(options)) {
  if (secret_.size() < 32) throw std::invalid_argument("HS256 secret must contain at least 32 bytes");
  if (secret_.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
    throw std::invalid_argument("HS256 secret is too large");
  if (options_.clockSkewSeconds < 0 || options_.clockSkewSeconds > 300)
    throw std::invalid_argument("JWT clock skew must be between 0 and 300 seconds");
}

JwtHs256Verifier::~JwtHs256Verifier() {
  if (!secret_.empty()) OPENSSL_cleanse(&secret_[0], secret_.size());
}

bool JwtHs256Verifier::verify(const std::string& token, Scope& out) const {
  if (token.empty() || token.size() > kMaxTokenBytes) return false;
  const size_t firstDot = token.find('.');
  if (firstDot == std::string::npos) return false;
  const size_t secondDot = token.find('.', firstDot + 1);
  if (secondDot == std::string::npos || token.find('.', secondDot + 1) != std::string::npos) return false;

  const std::string headerPart = token.substr(0, firstDot);
  const std::string payloadPart = token.substr(firstDot + 1, secondDot - firstDot - 1);
  const std::string signaturePart = token.substr(secondDot + 1);
  std::vector<uint8_t> headerBytes, payloadBytes, signatureBytes;
  if (!decodeBase64Url(headerPart, headerBytes) || !decodeBase64Url(payloadPart, payloadBytes) ||
      !decodeBase64Url(signaturePart, signatureBytes)) return false;

  const Json header = Json::parse(headerBytes.begin(), headerBytes.end(), nullptr, false);
  const Json claims = Json::parse(payloadBytes.begin(), payloadBytes.end(), nullptr, false);
  if (header.is_discarded() || !header.is_object() || claims.is_discarded() || !claims.is_object()) return false;
  const auto alg = header.find("alg");
  if (alg == header.end() || !alg->is_string() || alg->get<std::string>() != "HS256") return false;
  if (header.contains("crit")) return false; // no critical extensions are implemented here

  const std::string signingInput = token.substr(0, secondDot);
  unsigned char expected[EVP_MAX_MD_SIZE];
  unsigned int expectedLength = 0;
  if (HMAC(EVP_sha256(), secret_.data(), static_cast<int>(secret_.size()),
           reinterpret_cast<const unsigned char*>(signingInput.data()), signingInput.size(),
           expected, &expectedLength) == nullptr || expectedLength != 32 ||
      signatureBytes.size() != expectedLength ||
      CRYPTO_memcmp(expected, signatureBytes.data(), expectedLength) != 0) return false;

  int64_t expiresAt = 0;
  if (!getInteger(claims, "exp", expiresAt, true)) return false;
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  if (expiresAt <= now - options_.clockSkewSeconds) return false;

  int64_t notBefore = 0;
  if (claims.contains("nbf")) {
    if (!getInteger(claims, "nbf", notBefore, true) || notBefore > now + options_.clockSkewSeconds) return false;
  }
  if (!options_.issuer.empty()) {
    const auto issuer = claims.find("iss");
    if (issuer == claims.end() || !issuer->is_string() || issuer->get<std::string>() != options_.issuer) return false;
  }
  if (!options_.audience.empty()) {
    const auto audience = claims.find("aud");
    if (audience == claims.end() || !audienceMatches(*audience, options_.audience)) return false;
  }

  Scope verified;
  if (!parseScope(claims, verified)) return false;
  out = verified;
  return true;
}

}} // namespace rms::trades

#pragma once

// SBE wire codec for schema/trade.xml. One Aeron message contains one Trade.
// Wire format: 8-byte SBE header, 72-byte fixed block, then 11 length-prefixed UTF-8 strings.
// This is the project's explicit wire contract; replace with generated SBE code if/when the
// official SBE code generator is added to the build.

#include "../rows/rows.hpp"
#include "../rows/string_pool.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace rms { namespace trades { namespace sbe {

constexpr uint16_t kSchemaId = 1;
constexpr uint16_t kTemplateId = 1;
constexpr uint16_t kVersion = 0;
constexpr uint16_t kBlockLength = 72;
constexpr size_t kHeaderLength = 8;
constexpr size_t kFixedLength = kHeaderLength + kBlockLength;
constexpr uint32_t kMaxStringLength = 1u << 20; // defensive 1 MiB per string

namespace detail {
template <typename T> inline void putLE(uint8_t* p, T value) {
  static_assert(std::is_integral<T>::value, "integral wire type required");
  using U = typename std::make_unsigned<T>::type;
  U v = static_cast<U>(value);
  for (size_t i = 0; i < sizeof(T); ++i) p[i] = static_cast<uint8_t>(v >> (i * 8));
}
template <typename T> inline T getLE(const uint8_t* p) {
  static_assert(std::is_integral<T>::value, "integral wire type required");
  using U = typename std::make_unsigned<T>::type;
  U v = 0;
  for (size_t i = 0; i < sizeof(T); ++i) v |= static_cast<U>(p[i]) << (i * 8);
  return static_cast<T>(v);
}
inline bool appendString(uint8_t* dst, size_t cap, size_t& pos, const std::string& s) {
  if (s.size() > kMaxStringLength || s.size() > std::numeric_limits<uint32_t>::max()) return false;
  if (pos > cap || cap - pos < 4 || cap - pos - 4 < s.size()) return false;
  putLE<uint32_t>(dst + pos, static_cast<uint32_t>(s.size()));
  pos += 4;
  if (!s.empty()) std::memcpy(dst + pos, s.data(), s.size());
  pos += s.size();
  return true;
}
inline bool readString(const uint8_t* src, size_t len, size_t& pos, std::string& out) {
  if (pos > len || len - pos < 4) return false;
  const uint32_t n = getLE<uint32_t>(src + pos);
  pos += 4;
  if (n > kMaxStringLength || pos > len || len - pos < n) return false;
  out.assign(reinterpret_cast<const char*>(src + pos), n);
  pos += n;
  return true;
}
} // namespace detail

inline size_t encodedLength(const TradeInput& t) {
  size_t n = kFixedLength;
  const std::string* strings[] = {&t.tradeNum, &t.orderNum, &t.mainTradeId, &t.customId,
    &t.terminalId, &t.ctclId, &t.algoId, &t.memberCode, &t.scripDesc, &t.securityType, &t.refText};
  for (const auto* s : strings) {
    if (s->size() > kMaxStringLength || n > std::numeric_limits<size_t>::max() - 4 - s->size()) return 0;
    n += 4 + s->size();
  }
  return n;
}

// Returns false if the buffer is too small or a string exceeds the defensive length limit.
inline bool encodeTrade(const TradeInput& t, uint8_t* dst, size_t capacity, size_t& written) {
  written = 0;
  const size_t need = encodedLength(t);
  if (!dst || need == 0 || need > capacity || need < kFixedLength) return false;
  for (const std::string* s : {&t.tradeNum, &t.orderNum, &t.mainTradeId, &t.customId,
       &t.terminalId, &t.ctclId, &t.algoId, &t.memberCode, &t.scripDesc, &t.securityType, &t.refText}) {
    if (s->size() > kMaxStringLength) return false;
  }

  detail::putLE<uint16_t>(dst + 0, kBlockLength);
  detail::putLE<uint16_t>(dst + 2, kTemplateId);
  detail::putLE<uint16_t>(dst + 4, kSchemaId);
  detail::putLE<uint16_t>(dst + 6, kVersion);
  uint8_t* b = dst + kHeaderLength;
  detail::putLE<int64_t>(b + 0, t.inId);
  detail::putLE<int64_t>(b + 8, t.sqlDateTime);
  detail::putLE<int64_t>(b + 16, t.dateTime);
  detail::putLE<int64_t>(b + 24, t.strikePrice);
  detail::putLE<int64_t>(b + 32, t.tradePrice);
  detail::putLE<uint32_t>(b + 40, t.userId);
  detail::putLE<uint32_t>(b + 44, t.accountCode);
  detail::putLE<uint32_t>(b + 48, t.scripCode);
  detail::putLE<int32_t>(b + 52, t.expiryDate);
  detail::putLE<int32_t>(b + 56, t.tradeQty);
  detail::putLE<int32_t>(b + 60, t.pendingQty);
  detail::putLE<uint32_t>(b + 64, t.nullMask);
  detail::putLE<uint16_t>(b + 68, t.exchange);
  detail::putLE<uint8_t>(b + 70, t.optType);
  detail::putLE<uint8_t>(b + 71, t.buySellFlag);

  size_t pos = kFixedLength;
  const std::string* strings[] = {&t.tradeNum, &t.orderNum, &t.mainTradeId, &t.customId,
    &t.terminalId, &t.ctclId, &t.algoId, &t.memberCode, &t.scripDesc, &t.securityType, &t.refText};
  for (const auto* s : strings) if (!detail::appendString(dst, capacity, pos, *s)) return false;
  written = pos;
  return true;
}

// Encode directly from the engine's compact row without copying its eleven strings into
// a temporary TradeInput. Call this while the engine/string pool are safely readable
// (normally on the engine thread, before handing immutable bytes to a sender thread).
inline size_t encodedLength(const TradeRow& r, const StringPool& pool) {
  const StrId ids[] = {r.tradeNum, r.orderNum, r.mainTradeId, r.customId, r.terminalId,
    r.ctclId, r.algoId, r.memberCode, r.scripDesc, r.securityType, r.refText};
  size_t n = kFixedLength;
  for (StrId id : ids) {
    const size_t len = pool.get(id).size();
    if (len > kMaxStringLength || n > std::numeric_limits<size_t>::max() - 4 - len) return 0;
    n += 4 + len;
  }
  return n;
}

inline bool encodeTrade(const TradeRow& r, const StringPool& pool,
                        uint8_t* dst, size_t capacity, size_t& written) {
  written = 0;
  const size_t need = encodedLength(r, pool);
  if (!dst || need == 0 || need > capacity || need < kFixedLength) return false;

  detail::putLE<uint16_t>(dst + 0, kBlockLength);
  detail::putLE<uint16_t>(dst + 2, kTemplateId);
  detail::putLE<uint16_t>(dst + 4, kSchemaId);
  detail::putLE<uint16_t>(dst + 6, kVersion);
  uint8_t* b = dst + kHeaderLength;
  detail::putLE<int64_t>(b + 0, r.inId);
  detail::putLE<int64_t>(b + 8, r.sqlDateTime);
  detail::putLE<int64_t>(b + 16, r.dateTime);
  detail::putLE<int64_t>(b + 24, r.strikePrice);
  detail::putLE<int64_t>(b + 32, r.tradePrice);
  detail::putLE<uint32_t>(b + 40, r.userId);
  detail::putLE<uint32_t>(b + 44, r.accountCode);
  detail::putLE<uint32_t>(b + 48, r.scripCode);
  detail::putLE<int32_t>(b + 52, r.expiryDate);
  detail::putLE<int32_t>(b + 56, r.tradeQty);
  detail::putLE<int32_t>(b + 60, r.pendingQty);
  detail::putLE<uint32_t>(b + 64, r.nullMask);
  detail::putLE<uint16_t>(b + 68, r.exchange);
  detail::putLE<uint8_t>(b + 70, r.optType);
  detail::putLE<uint8_t>(b + 71, r.buySellFlag);

  const StrId ids[] = {r.tradeNum, r.orderNum, r.mainTradeId, r.customId, r.terminalId,
    r.ctclId, r.algoId, r.memberCode, r.scripDesc, r.securityType, r.refText};
  size_t pos = kFixedLength;
  for (StrId id : ids) {
    const std::string& value = pool.get(id);
    if (!detail::appendString(dst, capacity, pos, value)) return false;
  }
  written = pos;
  return true;
}

// Decodes one complete message into owned strings. `consumed` is optional and reports message size.
// A larger blockLength is accepted for SBE forward compatibility; unknown trailing fields in the
// fixed block are skipped. Unknown additional variable fields are not supported by schema version 0.
inline bool decodeTrade(const uint8_t* src, size_t length, TradeInput& out, size_t* consumed = nullptr) {
  if (consumed) *consumed = 0;
  if (!src || length < kHeaderLength) return false;
  const uint16_t block = detail::getLE<uint16_t>(src + 0);
  if (detail::getLE<uint16_t>(src + 2) != kTemplateId ||
      detail::getLE<uint16_t>(src + 4) != kSchemaId) return false;
  if (block < kBlockLength || static_cast<size_t>(block) > length - kHeaderLength) return false;

  TradeInput t;
  const uint8_t* b = src + kHeaderLength;
  t.inId = detail::getLE<int64_t>(b + 0);
  t.sqlDateTime = detail::getLE<int64_t>(b + 8);
  t.dateTime = detail::getLE<int64_t>(b + 16);
  t.strikePrice = detail::getLE<int64_t>(b + 24);
  t.tradePrice = detail::getLE<int64_t>(b + 32);
  t.userId = detail::getLE<uint32_t>(b + 40);
  t.accountCode = detail::getLE<uint32_t>(b + 44);
  t.scripCode = detail::getLE<uint32_t>(b + 48);
  t.expiryDate = detail::getLE<int32_t>(b + 52);
  t.tradeQty = detail::getLE<int32_t>(b + 56);
  t.pendingQty = detail::getLE<int32_t>(b + 60);
  t.nullMask = detail::getLE<uint32_t>(b + 64);
  t.exchange = detail::getLE<uint16_t>(b + 68);
  t.optType = detail::getLE<uint8_t>(b + 70);
  t.buySellFlag = detail::getLE<uint8_t>(b + 71);

  size_t pos = kHeaderLength + block;
  std::string* strings[] = {&t.tradeNum, &t.orderNum, &t.mainTradeId, &t.customId,
    &t.terminalId, &t.ctclId, &t.algoId, &t.memberCode, &t.scripDesc, &t.securityType, &t.refText};
  for (auto* s : strings) if (!detail::readString(src, length, pos, *s)) return false;
  out = std::move(t);
  if (consumed) *consumed = pos;
  return true;
}

}}} // namespace rms::trades::sbe

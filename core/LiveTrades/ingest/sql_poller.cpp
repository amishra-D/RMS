#include "sql_poller.hpp"

#ifndef _WIN32
#error "SqlTradePoller currently targets Windows ODBC (sql.h / sqlext.h / odbc32.lib)."
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sql.h>
#include <sqlext.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <thread>
#include <unordered_map>

namespace rms {
namespace trades {
namespace {

std::string trimCopy(const std::string& s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

std::string stripQuotes(const std::string& s) {
  if (s.size() >= 2 &&
      ((s.front() == '"' && s.back() == '"') ||
       (s.front() == '\'' && s.back() == '\''))) {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

template <size_t N>
void copyStr(char (&dst)[N], const char* src, SQLLEN ind) {
  if (ind == SQL_NULL_DATA || src == nullptr) {
    dst[0] = '\0';
    return;
  }
  const size_t len = std::min(std::strlen(src), N - 1);
  if (len > 0) std::memcpy(dst, src, len);
  dst[len] = '\0';
}

int64_t parseSqlDateTime(const char* s, SQLLEN ind) {
  if (ind == SQL_NULL_DATA || s == nullptr) return 0;
  int64_t out = 0;
  for (size_t i = 0; s[i] != '\0'; ++i) {
    if (s[i] >= '0' && s[i] <= '9') {
      out = out * 10 + (s[i] - '0');
    }
  }
  return out;
}

int32_t parseExpiryDate(const char* s, SQLLEN ind) {
  if (ind == SQL_NULL_DATA || s == nullptr) return 0;
  const size_t len = std::strlen(s);
  if (len < 9) return 0;
  if (!std::isdigit(static_cast<unsigned char>(s[0])) ||
      !std::isdigit(static_cast<unsigned char>(s[1]))) {
    return 0;
  }
  const int day = (s[0] - '0') * 10 + (s[1] - '0');
  char mon[4] = {
      static_cast<char>(std::tolower(static_cast<unsigned char>(s[2]))),
      static_cast<char>(std::tolower(static_cast<unsigned char>(s[3]))),
      static_cast<char>(std::tolower(static_cast<unsigned char>(s[4]))),
      '\0'
  };
  static const char* kMons[12] = {
      "jan","feb","mar","apr","may","jun","jul","aug","sep","oct","nov","dec"
  };
  int m = 0;
  for (int i = 0; i < 12; ++i) {
    if (std::strcmp(mon, kMons[i]) == 0) { m = i + 1; break; }
  }
  const int year = std::atoi(s + 5);
  if (m == 0 || year == 0) return 0;
  return year * 10000 + m * 100 + day;
}

// Parses exact SQL numeric(20,6) decimal string to Px6 (x 10^6),
// rounding half-away-from-zero if > 6 fractional digits exist.
int64_t parsePx6(const char* s, SQLLEN ind) {
  if (ind == SQL_NULL_DATA || s == nullptr || s[0] == '\0') return 0;
  size_t i = 0;
  while (s[i] == ' ') ++i;
  bool neg = false;
  if (s[i] == '-') { neg = true; ++i; }
  else if (s[i] == '+') { ++i; }

  int64_t intPart = 0;
  while (s[i] >= '0' && s[i] <= '9') {
    intPart = intPart * 10 + (s[i] - '0');
    ++i;
  }
  int64_t fracPart = 0;
  int fracDigits = 0;
  int roundDigit = 0;
  if (s[i] == '.') {
    ++i;
    while (s[i] >= '0' && s[i] <= '9') {
      const int d = s[i] - '0';
      if (fracDigits < 6) {
        fracPart = fracPart * 10 + d;
      } else if (fracDigits == 6) {
        roundDigit = d;
      }
      ++fracDigits;
      ++i;
    }
  }
  while (fracDigits < 6) {
    fracPart *= 10;
    ++fracDigits;
  }
  const int64_t val = intPart * 1000000LL + fracPart + (roundDigit >= 5 ? 1 : 0);
  return neg ? -val : val;
}

uint8_t parseOptType(const char* s, SQLLEN ind) {
  if (ind == SQL_NULL_DATA || s == nullptr) return static_cast<uint8_t>(OptType::None);
  if (std::strcmp(s, "CE") == 0 || std::strcmp(s, "ce") == 0) return static_cast<uint8_t>(OptType::CE);
  if (std::strcmp(s, "PE") == 0 || std::strcmp(s, "pe") == 0) return static_cast<uint8_t>(OptType::PE);
  return static_cast<uint8_t>(OptType::None);
}

uint8_t parseBuySell(const char* s, SQLLEN ind) {
  if (ind == SQL_NULL_DATA || s == nullptr) return 0;
  if (std::strcmp(s, "Buy") == 0 || std::strcmp(s, "BUY") == 0 ||
      std::strcmp(s, "buy") == 0 || std::strcmp(s, "B") == 0 ||
      std::strcmp(s, "1") == 0) {
    return 1;
  }
  return 0;
}

std::string getOdbcDiag(SQLSMALLINT handleType, SQLHANDLE handle) {
  SQLCHAR state[6] = {};
  SQLCHAR msg[512] = {};
  SQLINTEGER native = 0;
  SQLSMALLINT msgLen = 0;
  std::string out;
  for (SQLSMALLINT rec = 1; rec <= 4; ++rec) {
    const SQLRETURN rc = SQLGetDiagRecA(handleType, handle, rec, state, &native, msg, sizeof(msg), &msgLen);
    if (!SQL_SUCCEEDED(rc)) break;
    if (!out.empty()) out += " | ";
    out += "[";
    out += reinterpret_cast<const char*>(state);
    out += "] ";
    out += reinterpret_cast<const char*>(msg);
  }
  return out;
}

// One-time process-wide ODBC environment enabling TCP connection pooling.
SQLHENV sharedPooledEnv(std::string& errOut) {
  static SQLHENV env = SQL_NULL_HENV;
  static bool initialized = false;
  if (initialized) return env;

  // Enable pooling before allocating the environment handle.
  SQLSetEnvAttr(nullptr, SQL_ATTR_CONNECTION_POOLING,
                reinterpret_cast<SQLPOINTER>(SQL_CP_ONE_PER_HENV), 0);

  if (!SQL_SUCCEEDED(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env))) {
    errOut = "SQLAllocHandle(ENV) failed";
    return SQL_NULL_HENV;
  }
  SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION,
                reinterpret_cast<SQLPOINTER>(SQL_OV_ODBC3), 0);
  SQLSetEnvAttr(env, SQL_ATTR_CP_MATCH,
                reinterpret_cast<SQLPOINTER>(SQL_CP_RELAXED_MATCH), 0);
  initialized = true;
  return env;
}

} // namespace

bool loadSqlConfigFromEnv(const std::string& envPath, SqlPollerConfig& cfg, std::string& errOut) {
  std::ifstream f(envPath);
  if (!f) {
    errOut = "Cannot open env file: " + envPath;
    return false;
  }
  std::string line;
  while (std::getline(f, line)) {
    const std::string t = trimCopy(line);
    if (t.empty() || t[0] == '#') continue;
    const size_t eq = t.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = trimCopy(t.substr(0, eq));
    const std::string val = stripQuotes(trimCopy(t.substr(eq + 1)));

    if (key == "SERVER_DRIVER")        cfg.driver   = val;
    else if (key == "SERVER_NAME")     cfg.server   = val;
    else if (key == "SERVER_PORT")     cfg.port     = val;
    else if (key == "SERVER_DATABASE") cfg.database = val;
    else if (key == "SERVER_USERNAME") cfg.username = val;
    else if (key == "SERVER_PASSWORD") cfg.password = val;
  }
  if (cfg.server.empty() || cfg.database.empty()) {
    errOut = "Missing SERVER_NAME or SERVER_DATABASE in " + envPath;
    return false;
  }
  return true;
}

struct SqlTradePoller::Impl {
  SQLHENV  env  = SQL_NULL_HENV;
  SQLHDBC  dbc  = SQL_NULL_HDBC;
  SQLHSTMT stmt = SQL_NULL_HSTMT;

  SQLLEN   paramInId = 0;
  SQLULEN  rowsFetched = 0;
  size_t   batchSize = 256;

  // Column-wise fetch buffers matching exact 25 columns of dbo.tbTradeBook.
  std::vector<SQLBIGINT> inId;
  std::vector<char>      sqlDateTime;   // [batch][81]
  std::vector<char>      dateTime;      // [batch][81]
  std::vector<char>      tradeNum;      // [batch][81]
  std::vector<char>      orderNum;      // [batch][81]
  std::vector<char>      userId;        // [batch][21]
  std::vector<char>      terminalId;    // [batch][24]
  std::vector<char>      ctclId;        // [batch][24]
  std::vector<char>      algoId;        // [batch][24]
  std::vector<char>      accountCode;   // [batch][21]
  std::vector<char>      memberCode;    // [batch][24]
  std::vector<char>      scripCode;     // [batch][21]
  std::vector<char>      exchange;      // [batch][21]
  std::vector<char>      optType;       // [batch][8]
  std::vector<char>      expiryDate;    // [batch][81]
  std::vector<char>      strikePrice;   // [batch][40]
  std::vector<char>      scripDesc;     // [batch][81]
  std::vector<char>      buySellFlag;   // [batch][8]
  std::vector<SQLINTEGER> tradeQty;
  std::vector<char>      tradePrice;    // [batch][40]
  std::vector<SQLINTEGER> mainTradeId;
  std::vector<char>      securityType;  // [batch][24]
  std::vector<char>      refText;       // [batch][52]
  std::vector<SQLINTEGER> pendingQty;
  std::vector<SQLINTEGER> customId;

  // Length / NULL indicators for all 25 columns.
  std::vector<SQLLEN> ind[25];

  void allocBuffers(size_t n) {
    batchSize = n;
    inId.assign(n, 0);
    sqlDateTime.assign(n * 81, 0);
    dateTime.assign(n * 81, 0);
    tradeNum.assign(n * 81, 0);
    orderNum.assign(n * 81, 0);
    userId.assign(n * 21, 0);
    terminalId.assign(n * 24, 0);
    ctclId.assign(n * 24, 0);
    algoId.assign(n * 24, 0);
    accountCode.assign(n * 21, 0);
    memberCode.assign(n * 24, 0);
    scripCode.assign(n * 21, 0);
    exchange.assign(n * 21, 0);
    optType.assign(n * 8, 0);
    expiryDate.assign(n * 81, 0);
    strikePrice.assign(n * 40, 0);
    scripDesc.assign(n * 81, 0);
    buySellFlag.assign(n * 8, 0);
    tradeQty.assign(n, 0);
    tradePrice.assign(n * 40, 0);
    mainTradeId.assign(n, 0);
    securityType.assign(n * 24, 0);
    refText.assign(n * 52, 0);
    pendingQty.assign(n, 0);
    customId.assign(n, 0);
    for (int i = 0; i < 25; ++i) ind[i].assign(n, 0);
  }
};

uint64_t SqlTradePoller::nowNs() {
  static const double kNsPerTick = []() {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    return 1e9 / static_cast<double>(freq.QuadPart);
  }();
  LARGE_INTEGER cnt{};
  QueryPerformanceCounter(&cnt);
  return static_cast<uint64_t>(static_cast<double>(cnt.QuadPart) * kNsPerTick);
}

void SqlTradePoller::cpuPause() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
  _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#endif
}

void SqlTradePoller::sleepMsInterruptible(uint32_t ms, std::atomic<bool>& stopFlag) {
  const uint32_t step = 10;
  uint32_t elapsed = 0;
  while (elapsed < ms && !stopFlag.load(std::memory_order_acquire)) {
    const uint32_t d = std::min(step, ms - elapsed);
    std::this_thread::sleep_for(std::chrono::milliseconds(d));
    elapsed += d;
  }
}

SqlTradePoller::SqlTradePoller(const SqlPollerConfig& cfg)
    : cfg_(cfg), lastInId_(cfg.startAfterInId), impl_(new Impl()) {
  if (cfg_.batchSize < 1) cfg_.batchSize = 1;
  impl_->allocBuffers(cfg_.batchSize);
  stats_.lastInId.store(lastInId_, std::memory_order_relaxed);
}

SqlTradePoller::~SqlTradePoller() {
  disconnect();
  delete impl_;
  impl_ = nullptr;
}

void SqlTradePoller::setStartAfterInId(int64_t inId) {
  lastInId_ = inId;
  stats_.lastInId.store(inId, std::memory_order_relaxed);
}

void SqlTradePoller::disconnect() {
  if (impl_->stmt != SQL_NULL_HSTMT) {
    SQLFreeHandle(SQL_HANDLE_STMT, impl_->stmt);
    impl_->stmt = SQL_NULL_HSTMT;
  }
  if (impl_->dbc != SQL_NULL_HDBC) {
    if (connected_) {
      SQLDisconnect(impl_->dbc); // returns connection to ODBC pool
    }
    SQLFreeHandle(SQL_HANDLE_DBC, impl_->dbc);
    impl_->dbc = SQL_NULL_HDBC;
  }
  connected_ = false;
}

bool SqlTradePoller::connect(std::string& errOut) {
  disconnect();

  const uint64_t t0 = nowNs();
  impl_->env = sharedPooledEnv(errOut);
  if (impl_->env == SQL_NULL_HENV) return false;

  if (!SQL_SUCCEEDED(SQLAllocHandle(SQL_HANDLE_DBC, impl_->env, &impl_->dbc))) {
    errOut = "SQLAllocHandle(DBC) failed";
    return false;
  }

  const SQLULEN timeout = static_cast<SQLULEN>(cfg_.connectTimeoutS);
  SQLSetConnectAttr(impl_->dbc, SQL_LOGIN_TIMEOUT, reinterpret_cast<SQLPOINTER>(timeout), 0);
  SQLSetConnectAttr(impl_->dbc, SQL_ATTR_CONNECTION_TIMEOUT, reinterpret_cast<SQLPOINTER>(timeout), 0);

  // Build connection string (never logged).
  std::string connStr =
      "DRIVER={" + cfg_.driver + "};"
      "SERVER=" + cfg_.server + "," + cfg_.port + ";"
      "DATABASE=" + cfg_.database + ";"
      "UID=" + cfg_.username + ";"
      "PWD=" + cfg_.password + ";"
      "TrustServerCertificate=" + (cfg_.trustServerCertificate ? "yes" : "no") + ";";

  SQLCHAR outConn[1024] = {};
  SQLSMALLINT outLen = 0;
  const SQLRETURN rc = SQLDriverConnectA(
      impl_->dbc, nullptr,
      reinterpret_cast<SQLCHAR*>(const_cast<char*>(connStr.c_str())),
      SQL_NTS, outConn, sizeof(outConn), &outLen, SQL_DRIVER_NOPROMPT);

  if (!SQL_SUCCEEDED(rc)) {
    errOut = "SQLDriverConnect failed: " + getOdbcDiag(SQL_HANDLE_DBC, impl_->dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, impl_->dbc);
    impl_->dbc = SQL_NULL_HDBC;
    return false;
  }

  // Allocate and prepare the single reusable incremental poll statement.
  if (!SQL_SUCCEEDED(SQLAllocHandle(SQL_HANDLE_STMT, impl_->dbc, &impl_->stmt))) {
    errOut = "SQLAllocHandle(STMT) failed: " + getOdbcDiag(SQL_HANDLE_DBC, impl_->dbc);
    connected_ = true;
    disconnect();
    return false;
  }

  const std::string sql =
      "SELECT inID, SQLDateTime, DateTime, TradeNum, OrderNum, UserID, TerminalID, "
      "CTCLID, AlgoID, AccountCode, MemberCode, ScripCode, Exchange, OptType, "
      "ExpiryDate, StrikePrice, ScripDescription, BuySellFlag, TradeQty, TradePrice, "
      "MainTradeID, SecurityType, ReferenceText, PendingQty, CustomID "
      "FROM " + cfg_.tradeTable + " WHERE inID > ? ORDER BY inID ASC";

  if (!SQL_SUCCEEDED(SQLPrepareA(
          impl_->stmt,
          reinterpret_cast<SQLCHAR*>(const_cast<char*>(sql.c_str())),
          SQL_NTS))) {
    errOut = "SQLPrepare failed: " + getOdbcDiag(SQL_HANDLE_STMT, impl_->stmt);
    connected_ = true;
    disconnect();
    return false;
  }

  // Bind parameter 1: lastInId
  SQLBindParameter(impl_->stmt, 1, SQL_PARAM_INPUT, SQL_C_SBIGINT, SQL_BIGINT,
                   0, 0, &impl_->paramInId, 0, nullptr);

  // Configure column-wise array fetch for fast snapshot & batch polls.
  SQLSetStmtAttr(impl_->stmt, SQL_ATTR_ROW_BIND_TYPE, SQL_BIND_BY_COLUMN, 0);
  SQLSetStmtAttr(impl_->stmt, SQL_ATTR_ROW_ARRAY_SIZE,
                 reinterpret_cast<SQLPOINTER>(static_cast<SQLULEN>(impl_->batchSize)), 0);
  SQLSetStmtAttr(impl_->stmt, SQL_ATTR_ROWS_FETCHED_PTR, &impl_->rowsFetched, 0);

  auto bChar = [&](SQLUSMALLINT col, std::vector<char>& buf, SQLLEN width) {
    SQLBindCol(impl_->stmt, col, SQL_C_CHAR, buf.data(), width, impl_->ind[col - 1].data());
  };

  SQLBindCol(impl_->stmt, 1, SQL_C_SBIGINT, impl_->inId.data(), 0, impl_->ind[0].data());
  bChar(2,  impl_->sqlDateTime,  81);
  bChar(3,  impl_->dateTime,     81);
  bChar(4,  impl_->tradeNum,     81);
  bChar(5,  impl_->orderNum,     81);
  bChar(6,  impl_->userId,       21);
  bChar(7,  impl_->terminalId,   24);
  bChar(8,  impl_->ctclId,       24);
  bChar(9,  impl_->algoId,       24);
  bChar(10, impl_->accountCode,  21);
  bChar(11, impl_->memberCode,   24);
  bChar(12, impl_->scripCode,    21);
  bChar(13, impl_->exchange,     21);
  bChar(14, impl_->optType,       8);
  bChar(15, impl_->expiryDate,   81);
  bChar(16, impl_->strikePrice,  40);
  bChar(17, impl_->scripDesc,    81);
  bChar(18, impl_->buySellFlag,   8);
  SQLBindCol(impl_->stmt, 19, SQL_C_SLONG, impl_->tradeQty.data(), 0, impl_->ind[18].data());
  bChar(20, impl_->tradePrice,   40);
  SQLBindCol(impl_->stmt, 21, SQL_C_SLONG, impl_->mainTradeId.data(), 0, impl_->ind[20].data());
  bChar(22, impl_->securityType, 24);
  bChar(23, impl_->refText,      52);
  SQLBindCol(impl_->stmt, 24, SQL_C_SLONG, impl_->pendingQty.data(), 0, impl_->ind[23].data());
  SQLBindCol(impl_->stmt, 25, SQL_C_SLONG, impl_->customId.data(), 0, impl_->ind[24].data());

  connected_ = true;
  stats_.connects.fetch_add(1, std::memory_order_relaxed);
  stats_.handshakeUs.store((nowNs() - t0) / 1000ULL, std::memory_order_relaxed);
  return true;
}

bool SqlTradePoller::loadGroupDealers(std::vector<RawGroupDealers>& out, std::string& errOut) {
  out.clear();
  if (!connected_) {
    errOut = "Not connected";
    return false;
  }
  const uint64_t t0 = nowNs();
  SQLHSTMT st = SQL_NULL_HSTMT;
  if (!SQL_SUCCEEDED(SQLAllocHandle(SQL_HANDLE_STMT, impl_->dbc, &st))) {
    errOut = "SQLAllocHandle(dealerMap stmt) failed: " + getOdbcDiag(SQL_HANDLE_DBC, impl_->dbc);
    return false;
  }

  const std::string sql =
      "SELECT GroupCode, DealerCode FROM " + cfg_.dealerMapTable;
  const SQLRETURN rc = SQLExecDirectA(
      st, reinterpret_cast<SQLCHAR*>(const_cast<char*>(sql.c_str())), SQL_NTS);
  if (!SQL_SUCCEEDED(rc)) {
    errOut = "SQLExecDirect(Config_DealerMap) failed: " + getOdbcDiag(SQL_HANDLE_STMT, st);
    SQLFreeHandle(SQL_HANDLE_STMT, st);
    return false;
  }

  char grp[32] = {};
  char dlr[48] = {};
  SQLLEN gInd = 0, dInd = 0;
  SQLBindCol(st, 1, SQL_C_CHAR, grp, sizeof(grp), &gInd);
  SQLBindCol(st, 2, SQL_C_CHAR, dlr, sizeof(dlr), &dInd);

  std::unordered_map<std::string, std::vector<std::string>> grouped;
  while (SQL_SUCCEEDED(SQLFetch(st))) {
    if (gInd == SQL_NULL_DATA || dInd == SQL_NULL_DATA) continue;
    if (grp[0] == '\0' || dlr[0] == '\0') continue;
    grouped[grp].push_back(dlr);
  }
  SQLFreeHandle(SQL_HANDLE_STMT, st);

  out.reserve(grouped.size());
  for (auto& kv : grouped) {
    RawGroupDealers entry;
    entry.groupCode = kv.first;
    entry.dealers   = std::move(kv.second);
    out.push_back(std::move(entry));
  }
  stats_.dealerMapLoadUs.store((nowNs() - t0) / 1000ULL, std::memory_order_relaxed);
  return true;
}

int64_t SqlTradePoller::pollBatch(std::vector<TradeEvent>& out, std::string& errOut) {
  out.clear();
  if (!connected_) {
    errOut = "Not connected";
    return -1;
  }

  const uint64_t t0 = nowNs();
  SQLCloseCursor(impl_->stmt); // safe even when no cursor is open

  impl_->paramInId = (lastInId_ > cfg_.safetyOverlap) ? (lastInId_ - cfg_.safetyOverlap) : 0;
  const SQLRETURN execRc = SQLExecute(impl_->stmt);
  if (!SQL_SUCCEEDED(execRc) && execRc != SQL_NO_DATA) {
    errOut = "SQLExecute failed: " + getOdbcDiag(SQL_HANDLE_STMT, impl_->stmt);
    return -1;
  }

  int64_t maxSeen = lastInId_;
  int64_t totalFetched = 0;

  while (true) {
    impl_->rowsFetched = 0;
    const SQLRETURN fRc = SQLFetch(impl_->stmt);
    if (fRc == SQL_NO_DATA) break;
    if (!SQL_SUCCEEDED(fRc)) {
      errOut = "SQLFetch failed: " + getOdbcDiag(SQL_HANDLE_STMT, impl_->stmt);
      SQLCloseCursor(impl_->stmt);
      return -1;
    }

    const size_t n = static_cast<size_t>(impl_->rowsFetched);
    out.reserve(out.size() + n);
    for (size_t i = 0; i < n; ++i) {
      TradeEvent ev;
      ev.inId = static_cast<int64_t>(impl_->inId[i]);
      if (ev.inId > maxSeen) maxSeen = ev.inId;

      const char* sSqlDt = &impl_->sqlDateTime[i * 81];
      const char* sDt    = &impl_->dateTime[i * 81];
      const char* sTrd   = &impl_->tradeNum[i * 81];
      const char* sOrd   = &impl_->orderNum[i * 81];
      const char* sUsr   = &impl_->userId[i * 21];
      const char* sTerm  = &impl_->terminalId[i * 24];
      const char* sCtcl  = &impl_->ctclId[i * 24];
      const char* sAlgo  = &impl_->algoId[i * 24];
      const char* sAcct  = &impl_->accountCode[i * 21];
      const char* sMem   = &impl_->memberCode[i * 24];
      const char* sScrip = &impl_->scripCode[i * 21];
      const char* sExch  = &impl_->exchange[i * 21];
      const char* sOpt   = &impl_->optType[i * 8];
      const char* sExp   = &impl_->expiryDate[i * 81];
      const char* sStrk  = &impl_->strikePrice[i * 40];
      const char* sDesc  = &impl_->scripDesc[i * 81];
      const char* sBs    = &impl_->buySellFlag[i * 8];
      const char* sPx    = &impl_->tradePrice[i * 40];
      const char* sSecT  = &impl_->securityType[i * 24];
      const char* sRef   = &impl_->refText[i * 52];

      auto markNull = [&](FieldId f, int colIdx) {
        if (impl_->ind[colIdx][i] == SQL_NULL_DATA) ev.nullMask |= nullBit(f);
      };

      markNull(FieldId::InId,         0);
      markNull(FieldId::SqlDateTime,  1);
      markNull(FieldId::DateTime,     2);
      markNull(FieldId::TradeNum,     3);
      markNull(FieldId::OrderNum,     4);
      markNull(FieldId::UserId,       5);
      markNull(FieldId::TerminalId,   6);
      markNull(FieldId::CtclId,       7);
      markNull(FieldId::AlgoId,       8);
      markNull(FieldId::AccountCode,  9);
      markNull(FieldId::MemberCode,   10);
      markNull(FieldId::ScripCode,    11);
      markNull(FieldId::Exchange,     12);
      markNull(FieldId::OptType,      13);
      markNull(FieldId::ExpiryDate,   14);
      markNull(FieldId::StrikePrice,  15);
      markNull(FieldId::ScripDesc,    16);
      markNull(FieldId::BuySellFlag,  17);
      markNull(FieldId::TradeQty,     18);
      markNull(FieldId::TradePrice,   19);
      markNull(FieldId::MainTradeId,  20);
      markNull(FieldId::SecurityType, 21);
      markNull(FieldId::RefText,      22);
      markNull(FieldId::PendingQty,   23);
      markNull(FieldId::CustomId,     24);

      ev.sqlDateTime = parseSqlDateTime(sSqlDt, impl_->ind[1][i]);
      ev.dateTime    = parseSqlDateTime(sDt,    impl_->ind[2][i]);
      copyStr(ev.tradeNum,     sTrd,   impl_->ind[3][i]);
      copyStr(ev.orderNum,     sOrd,   impl_->ind[4][i]);
      copyStr(ev.userId,       sUsr,   impl_->ind[5][i]);
      copyStr(ev.terminalId,   sTerm,  impl_->ind[6][i]);
      copyStr(ev.ctclId,       sCtcl,  impl_->ind[7][i]);
      copyStr(ev.algoId,       sAlgo,  impl_->ind[8][i]);
      copyStr(ev.accountCode,  sAcct,  impl_->ind[9][i]);
      copyStr(ev.memberCode,   sMem,   impl_->ind[10][i]);
      copyStr(ev.scripCode,    sScrip, impl_->ind[11][i]);
      copyStr(ev.exchange,     sExch,  impl_->ind[12][i]);
      ev.optType     = parseOptType(sOpt, impl_->ind[13][i]);
      ev.expiryDate  = parseExpiryDate(sExp, impl_->ind[14][i]);
      ev.strikePrice = parsePx6(sStrk, impl_->ind[15][i]);
      copyStr(ev.scripDesc,    sDesc,  impl_->ind[16][i]);
      ev.buySellFlag = parseBuySell(sBs, impl_->ind[17][i]);
      ev.tradeQty    = (impl_->ind[18][i] == SQL_NULL_DATA) ? 0 : static_cast<int32_t>(impl_->tradeQty[i]);
      ev.tradePrice  = parsePx6(sPx, impl_->ind[19][i]);
      ev.mainTradeId = (impl_->ind[20][i] == SQL_NULL_DATA) ? 0 : static_cast<int32_t>(impl_->mainTradeId[i]);
      copyStr(ev.securityType, sSecT,  impl_->ind[21][i]);
      copyStr(ev.refText,      sRef,   impl_->ind[22][i]);
      ev.pendingQty  = (impl_->ind[23][i] == SQL_NULL_DATA) ? 0 : static_cast<int32_t>(impl_->pendingQty[i]);
      ev.customId    = (impl_->ind[24][i] == SQL_NULL_DATA) ? 0 : static_cast<int32_t>(impl_->customId[i]);

      out.push_back(ev);
      ++totalFetched;
    }
  }

  SQLCloseCursor(impl_->stmt);
  lastInId_ = maxSeen;
  stats_.lastInId.store(maxSeen, std::memory_order_relaxed);
  stats_.pollsExecuted.fetch_add(1, std::memory_order_relaxed);
  stats_.rowsFetched.fetch_add(static_cast<uint64_t>(totalFetched), std::memory_order_relaxed);
  stats_.lastPollUs.store((nowNs() - t0) / 1000ULL, std::memory_order_relaxed);
  return totalFetched;
}

} // namespace trades
} // namespace rms

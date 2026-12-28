#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <string>

namespace rms {
namespace trades {

struct ClickHouseConfig {
  std::string host            = "127.0.0.1";
  uint16_t    port            = 9000;        // 9000 = plain native TCP, 9440 = TLS native TCP
  std::string database        = "rms";
  std::string user            = "default";
  std::string password;
  std::string table           = "live_trades";
  bool        useTls          = false;
  uint32_t    batchSize       = 10000;       // flush once >= batchSize rows are buffered
  uint32_t    flushIntervalMs = 500;         // or after flushIntervalMs ms
};

inline std::string chTrim(const std::string& s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

inline std::string chStripQuotes(const std::string& s) {
  if (s.size() >= 2 &&
      ((s.front() == '"' && s.back() == '"') ||
       (s.front() == '\'' && s.back() == '\''))) {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

// Reads CH_* settings from a .env file without logging or echoing secrets.
// Can share the same .env file as SQL Server (SERVER_* keys are ignored here).
inline bool loadClickHouseConfigFromEnv(const std::string& envPath,
                                        ClickHouseConfig& cfg,
                                        std::string& errOut) {
  std::ifstream f(envPath);
  if (!f) {
    errOut = "Cannot open env file: " + envPath;
    return false;
  }
  std::string line;
  while (std::getline(f, line)) {
    const std::string t = chTrim(line);
    if (t.empty() || t[0] == '#') continue;
    const size_t eq = t.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = chTrim(t.substr(0, eq));
    const std::string val = chStripQuotes(chTrim(t.substr(eq + 1)));

    if (key == "CH_HOST")          cfg.host = val;
    else if (key == "CH_PORT")     cfg.port = static_cast<uint16_t>(std::atoi(val.c_str()));
    else if (key == "CH_DATABASE") cfg.database = val;
    else if (key == "CH_USER")     cfg.user = val;
    else if (key == "CH_PASSWORD") cfg.password = val;
    else if (key == "CH_TABLE")    cfg.table = val;
    else if (key == "CH_USE_TLS")  cfg.useTls = (val == "1" || val == "true" || val == "TRUE" || val == "yes");
    else if (key == "CH_BATCH_SIZE") cfg.batchSize = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 10));
    else if (key == "CH_FLUSH_MS")   cfg.flushIntervalMs = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 10));
  }
  if (cfg.host.empty() || cfg.database.empty() || cfg.table.empty()) {
    errOut = "Missing CH_HOST, CH_DATABASE, or CH_TABLE in " + envPath;
    return false;
  }
  return true;
}

} // namespace trades
} // namespace rms

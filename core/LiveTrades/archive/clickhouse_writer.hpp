#pragma once

#include "../engine/engine.hpp"
#include "../rows/event_adapter.hpp"
#include "clickhouse_config.hpp"

#include <atomic>
#include <cstdint>
#include <string>

namespace rms {
namespace trades {

struct ColdWriterStats {
  std::atomic<uint64_t> batchesCommitted{0};
  std::atomic<uint64_t> rowsCommitted{0};
  std::atomic<uint64_t> writeErrors{0};
  std::atomic<int64_t>  persistedInId{0};
};

// Async cold-path writer draining Engine rows sequentially into ClickHouse.
// Never call flush/run on the Engine hot thread — run on a dedicated background thread.
// Advances Engine::setColdPersistedInId() ONLY after ClickHouse commits each batch,
// gating both crash recovery and safe eviction / EOD reset.
class ClickHouseColdWriter {
public:
  explicit ClickHouseColdWriter(const ClickHouseConfig& cfg);
  ~ClickHouseColdWriter();

  ClickHouseColdWriter(const ClickHouseColdWriter&) = delete;
  ClickHouseColdWriter& operator=(const ClickHouseColdWriter&) = delete;

  bool connect(std::string& errOut);
  bool isAvailable() const;

  // Drains [flushedIdx_ .. eng.publishedCount()) into ClickHouse in batches.
  // Returns number of rows committed (>= 0), or -1 on error.
  int64_t flushOnce(Engine& eng,
                    const CodeMapper& dealers,
                    const CodeMapper& brokers,
                    const CodeMapper& exchanges,
                    const CodeMapper& scrips,
                    std::string& errOut);

  // Background loop flushing every flushIntervalMs or when batchSize rows accumulate.
  void runLoop(Engine& eng,
               const CodeMapper& dealers,
               const CodeMapper& brokers,
               const CodeMapper& exchanges,
               const CodeMapper& scrips,
               std::atomic<bool>& stopFlag);

  size_t                 flushedIdx() const noexcept { return flushedIdx_; }
  void                   resetCursor() noexcept { flushedIdx_ = 0; }
  const ColdWriterStats& stats() const noexcept { return stats_; }

private:
  ClickHouseConfig cfg_;
  ColdWriterStats  stats_;
  size_t           flushedIdx_ = 0;
  bool             connected_  = false;

  struct Impl;
  Impl* impl_ = nullptr;
};

} // namespace trades
} // namespace rms

#pragma once

#include <array>
#include <cstddef>
#include <memory>

#include "update.h"

struct ActivitySnapshot {
  static constexpr std::size_t kHistorySize = 60;

  double download_bytes_per_sec = 0.0;
  float cpu_percent = 0.0f;
  float peak_download_mbps = 0.0f;
  std::size_t history_offset = 0;
  std::array<float, kHistorySize> download_mbps_history{};
  std::array<float, kHistorySize> cpu_percent_history{};
};

class SystemActivityMonitor {
public:
  SystemActivityMonitor();
  ~SystemActivityMonitor();

  SystemActivityMonitor(const SystemActivityMonitor &) = delete;
  SystemActivityMonitor &operator=(const SystemActivityMonitor &) = delete;

  void set_fake_mode(bool enabled, UpdateTaskState state);
  ActivitySnapshot snapshot() const;

private:
  class Impl;
  std::unique_ptr<Impl> impl;
};

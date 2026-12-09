// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
// clang-format on

#include "activity.h"
#include "hwinfo/monitoring.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace {

constexpr auto kSampleInterval = std::chrono::milliseconds(500);
constexpr double kBytesPerMegabyte = 1024.0 * 1024.0;

std::uint64_t ReadSystemRxBytes() {
  PMIB_IF_TABLE2 table = nullptr;
  if (GetIfTable2(&table) != NO_ERROR || table == nullptr)
    return 0;

  std::uint64_t hardware_rx = 0;
  std::uint64_t fallback_rx = 0;
  bool found_hardware = false;

  for (ULONG i = 0; i < table->NumEntries; ++i) {
    const MIB_IF_ROW2 &row = table->Table[i];
    if (row.OperStatus != IfOperStatusUp ||
        row.Type == IF_TYPE_SOFTWARE_LOOPBACK ||
        row.InterfaceAndOperStatusFlags.FilterInterface) {
      continue;
    }

    fallback_rx += row.InOctets;
    if (row.InterfaceAndOperStatusFlags.HardwareInterface) {
      found_hardware = true;
      hardware_rx += row.InOctets;
    }
  }

  FreeMibTable(table);
  return found_hardware ? hardware_rx : fallback_rx;
}

} // namespace

class SystemActivityMonitor::Impl {
public:
  Impl() : worker([this] { run(); }) {}

  ~Impl() {
    {
      std::lock_guard lock(mutex);
      stopping = true;
    }
    condition.notify_one();
    worker.join();
  }

  void set_fake_mode(bool enabled, UpdateTaskState state) {
    std::lock_guard lock(mutex);
    fake_mode = enabled;
    fake_state = state;
  }

  ActivitySnapshot snapshot() const {
    std::lock_guard lock(mutex);
    return data;
  }

private:
  void push_sample(double download_bps, float cpu_pct) {
    const float download_mbps =
        static_cast<float>(std::max(0.0, download_bps / kBytesPerMegabyte));
    const float clamped_cpu = std::clamp(cpu_pct, 0.0f, 100.0f);

    std::lock_guard lock(mutex);
    data.download_bytes_per_sec = std::max(0.0, download_bps);
    data.cpu_percent = clamped_cpu;
    data.download_mbps_history[data.history_offset] = download_mbps;
    data.cpu_percent_history[data.history_offset] = clamped_cpu;
    data.history_offset =
        (data.history_offset + 1) % ActivitySnapshot::kHistorySize;

    float peak = 0.0f;
    for (float sample : data.download_mbps_history)
      peak = std::max(peak, sample);
    data.peak_download_mbps = peak;
  }

  void run() {
    hwinfo::CpuSampler cpu_sampler;
    bool has_net_baseline = false;
    std::uint64_t prev_rx_bytes = 0;
    auto prev_time = std::chrono::steady_clock::now();
    std::size_t fake_tick = 0;

    while (true) {
      {
        std::unique_lock lock(mutex);
        condition.wait_for(lock, kSampleInterval, [this] { return stopping; });
        if (stopping)
          break;
      }

      bool use_fake = false;
      UpdateTaskState sim_state = UpdateTaskState::idle;
      {
        std::lock_guard lock(mutex);
        use_fake = fake_mode;
        sim_state = fake_state;
      }

      if (use_fake) {
        ++fake_tick;
        const double wave =
            0.5 + 0.5 * std::sin(static_cast<double>(fake_tick) * 0.45);
        double sim_bps = 0.0;
        float sim_cpu = 3.0f + static_cast<float>(wave * 3.0);
        if (sim_state == UpdateTaskState::downloading) {
          sim_bps = (10.0 + wave * 18.0) * kBytesPerMegabyte;
          sim_cpu = 14.0f + static_cast<float>(wave * 10.0);
        } else if (sim_state == UpdateTaskState::installing) {
          sim_bps = 128.0 * 1024.0 * wave;
          sim_cpu = 42.0f + static_cast<float>(wave * 28.0);
        } else if (sim_state == UpdateTaskState::searching) {
          sim_bps = 350.0 * 1024.0 * wave;
          sim_cpu = 12.0f + static_cast<float>(wave * 8.0);
        }
        push_sample(sim_bps, sim_cpu);
        continue;
      }

      const auto now = std::chrono::steady_clock::now();
      const std::uint64_t cur_rx_bytes = ReadSystemRxBytes();
      double download_bps = 0.0;
      if (has_net_baseline) {
        const double dt =
            std::chrono::duration<double>(now - prev_time).count();
        if (dt > 0.0 && cur_rx_bytes >= prev_rx_bytes)
          download_bps = static_cast<double>(cur_rx_bytes - prev_rx_bytes) / dt;
      }
      prev_rx_bytes = cur_rx_bytes;
      prev_time = now;
      has_net_baseline = true;

      float cpu_pct = 0.0f;
      if (auto cpu_load = cpu_sampler.sample())
        cpu_pct = static_cast<float>(cpu_load->total * 100.0);

      push_sample(download_bps, cpu_pct);
    }
  }

  mutable std::mutex mutex;
  std::condition_variable condition;
  ActivitySnapshot data;
  bool stopping = false;
  bool fake_mode = false;
  UpdateTaskState fake_state = UpdateTaskState::idle;
  std::thread worker;
};

SystemActivityMonitor::SystemActivityMonitor() : impl(std::make_unique<Impl>()) {}

SystemActivityMonitor::~SystemActivityMonitor() = default;

void SystemActivityMonitor::set_fake_mode(bool enabled, UpdateTaskState state) {
  impl->set_fake_mode(enabled, state);
}

ActivitySnapshot SystemActivityMonitor::snapshot() const {
  return impl->snapshot();
}

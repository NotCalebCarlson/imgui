#include <format>
#include <sstream>
#include <utility>

#include "counter.h"
#include "hardware.h"
#include "hwinfo/hwinfo.h"
#include "log.h"
#include "network.h"
#include "safe_thread.h"

namespace {

void RefreshHardwareSpecs(SafeThread<HardwareSpecs> *thread) {
    application_log.append("[Hardware] Refreshing specs...\n");

    auto computer = hwinfo::computer();
    if (!computer || !computer->model) {
        application_log.append("[Hardware] [Info] Computer model information unavailable\n");
    } else {
        auto model = *computer->model;
        {
            auto data = thread->Lock();
            data->computer_model = model;
        }
        application_log.append(std::format("[Hardware] Computer Model: {}\n", model));
    }

    if (thread->MasterRequestingStop()) {
        application_log.append("[Hardware] Spec refresh stopped.\n");
        return;
    }

    auto cpus = hwinfo::cpus();
    if (!cpus) {
        application_log.append("[Hardware] [Info] Processor information unavailable\n");
    } else {
        std::vector<std::string> processors;
        for (const auto &cpu : *cpus) {
            if (cpu.model.empty()) {
                application_log.append("[Hardware] [Info] Processor model name unavailable\n");
            } else {
                processors.push_back(cpu.model);
                application_log.append(std::format("[Hardware] Processor: {}\n", cpu.model));
            }
        }
        auto data = thread->Lock();
        data->processors = std::move(processors);
    }

    if (thread->MasterRequestingStop()) {
        application_log.append("[Hardware] Spec refresh stopped.\n");
        return;
    }

    auto memory = hwinfo::memory();
    if (!memory || !memory->modules) {
        application_log.append("[Hardware] [Info] Memory information unavailable\n");
    } else {
        std::string formatted_memory;
        {
            auto data = thread->Lock();
            data->memory_module_count = static_cast<int>(memory->modules->size());
            float total_capacity = 0;
            for (const auto &module : *memory->modules) {
                if (!module.size) {
                    application_log.append("[Hardware] [Info] Memory module size unavailable\n");
                } else {
                    total_capacity += module.size->to(hwinfo::Bytes::unit_type::GiB);
                }
            }
            formatted_memory = std::format("{:.1f} GB", total_capacity);
            data->memory = formatted_memory;
        }
        application_log.append(std::format("[Hardware] Memory: {}\n", formatted_memory));
    }

    if (thread->MasterRequestingStop()) {
        application_log.append("[Hardware] Spec refresh stopped.\n");
        return;
    }

    auto storage_devices = hwinfo::disks();
    if (!storage_devices) {
        application_log.append("[Hardware] [Info] Storage device information unavailable\n");
    } else {
        std::vector<std::string> disks;
        for (const auto &disk : *storage_devices) {
            if (!disk.model) {
                application_log.append("[Hardware] [Info] Storage device model unavailable\n");
                continue;
            }

            std::ostringstream description;
            if (disk.mount_points.empty()) {
                description << "[Unmounted] ";
            } else {
                description << "[";
                for (std::size_t i = 0; i < disk.mount_points.size(); ++i) {
                    if (i > 0)
                        description << ", ";
                    description << disk.mount_points[i].path;
                }
                description << "] ";
            }
            description << *disk.model << " " << disk.size.to(hwinfo::Bytes::unit_type::GiB)
                        << " GB";
            disks.push_back(description.str());
            application_log.append(std::format("[Hardware] Storage: {}\n", disks.back()));
        }
        auto data = thread->Lock();
        data->storage_devices = std::move(disks);
    }

    if (thread->MasterRequestingStop()) {
        application_log.append("[Hardware] Spec refresh stopped.\n");
        return;
    }

    {
        auto data = thread->Lock();
        data->wifi_adapter = "Checking...";
        data->searched_for_wifi_adapter = false;
    }
    const WifiDetectionResult wifi_result = DetectWifiInterfaces();
    {
        auto data = thread->Lock();
        data->searched_for_wifi_adapter = true;
        switch (wifi_result) {
        case WifiDetectionResult::interfaces_found:
            data->wifi_adapter = "Yes";
            break;
        case WifiDetectionResult::none_found:
            data->wifi_adapter = "No";
            break;
        case WifiDetectionResult::unavailable:
            data->wifi_adapter = "Unable to check";
            break;
        }
    }

    {
        auto data = thread->Lock();
        data->bluetooth = "Checking...";
        data->searched_for_bluetooth = false;
    }
    const BluetoothDetectionResult bluetooth_result = DetectBluetoothRadios();
    {
        auto data = thread->Lock();
        data->searched_for_bluetooth = true;
        switch (bluetooth_result) {
        case BluetoothDetectionResult::found:
            data->bluetooth = "Yes";
            break;
        case BluetoothDetectionResult::none_found:
            data->bluetooth = "No";
            break;
        case BluetoothDetectionResult::unavailable:
            data->bluetooth = "Unable to check";
            break;
        }
    }

    application_log.append("[Hardware] Specs refreshed\n");
}

} // namespace

class HardwareMonitor::Impl {
  public:
    HardwareSpecs data;
    Counter counter;
    SafeThread<HardwareSpecs> thread{data, RefreshHardwareSpecs};
};

HardwareMonitor::HardwareMonitor() : impl(std::make_unique<Impl>()) {}

HardwareMonitor::~HardwareMonitor() = default;

void HardwareMonitor::start() {
    impl->thread.SoftJoin();
    if (!impl->thread.running.load()) {
        impl->counter.start_counter();
        impl->thread.Start();
    }
}

void HardwareMonitor::request_stop() { impl->thread.RequestStop(); }

bool HardwareMonitor::soft_join() { return impl->thread.SoftJoin(); }

bool HardwareMonitor::is_running() const { return impl->thread.running.load(); }

std::string HardwareMonitor::elapsed() const { return impl->counter.update(); }

HardwareSpecs HardwareMonitor::snapshot() {
    auto data = impl->thread.Lock();
    return *data.operator->();
}

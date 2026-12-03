#pragma once

#include <memory>
#include <string>
#include <vector>

struct HardwareSpecs {
    std::string computer_model;
    std::vector<std::string> processors{""};
    std::string memory;
    int memory_module_count = 0;
    std::vector<std::string> storage_devices;
    std::string wifi_adapter;
    bool searched_for_wifi_adapter = false;
    std::string bluetooth = "Not checked";
    bool searched_for_bluetooth = false;
};

class HardwareMonitor {
  private:
    class Impl;
    std::unique_ptr<Impl> impl;

  public:
    HardwareMonitor();
    ~HardwareMonitor();

    HardwareMonitor(const HardwareMonitor &) = delete;
    HardwareMonitor &operator=(const HardwareMonitor &) = delete;

    void start();
    void request_stop();
    bool soft_join();
    bool is_running() const;
    std::string elapsed() const;
    HardwareSpecs snapshot();
};

#include "ui.h"
#include "imgui.h"
#include <windows.h>
#include "safe_thread.hpp"
#include "counter.hpp"
#include "hwinfo/hwinfo.h"

using namespace ImGui;

/*############################################################# Hardware Specs #############################################################*/

struct HardwareSpecs {
    Counter counter;
    std::string computer_model;
    std::string processor;
    std::string memory;
    std::string system_storage;
    std::string wifi_adapter;
    std::string bluetooth;
};

void T_RefreshSpecs(SafeThread<HardwareSpecs>* thread)
{
    auto cpus = hwinfo::cpus();
    if (!cpus) {
        std::cout << std::format("hwinfo error: {}", cpus.error()) << std::endl;
    }
    for (const auto& cpu : *cpus) {
        std::ostringstream oss;
        oss << "Processor: " << cpu.vendor;
        {
            auto data = thread->Lock();
            data->processor = oss.str();
        }
        
        std::cout << cpu.vendor << std::endl;
        std::cout << cpu.physical_cores << std::endl;
        std::cout << cpu.logical_cores << std::endl;
        if (!cpu.cores.empty())
            std::cout << "has MHz: " << cpu.cores[0].base_frequency.has_value() << std::endl;
    }

}

HardwareSpecs hardware_data{};
SafeThread<HardwareSpecs> thread_hardware_specs(hardware_data, T_RefreshSpecs);

void RenderHardwareSpecs(ImGuiTableFlags table_flags) {

    SeparatorText("System Hardware Info");

    if (Button("Refresh Hardware Specs")) {
        if (!thread_hardware_specs.running.load()) {
            auto data = thread_hardware_specs.Lock();
            data->counter.start_counter();
        }
        thread_hardware_specs.Start();
    }
    thread_hardware_specs.SoftJoin();

    SameLine();
    if (Button("Stop Early")) {
        thread_hardware_specs.RequestStop();
    }

    if (thread_hardware_specs.running.load()){
        auto data = thread_hardware_specs.Lock();
        std::ostringstream oss;
        oss << "Running for " << data->counter.update();
        SameLine();
        Text(oss.str().c_str());
    }
    {
        auto data = thread_hardware_specs.Lock();
        Text(data->processor.c_str());
    }

    if (BeginTable("Hardware Specs Table", 2, table_flags))
    {
        TableSetupColumn("Item");
        TableSetupColumn("Value");
        TableHeadersRow();

        TableNextColumn();
        Text("Computr Model");
        TableNextColumn();
        Text("Dell Optiplex 7460");
        TableNextColumn();
        Text("Processor");
        TableNextColumn();
        Text("Intel i7 8th gen");
        TableNextColumn();
        Text("Memory");
        TableNextColumn();
        Text("16 GB DDR4");

        TableNextColumn();
        Text("System Drive");
        TableNextColumn();
        Text("256 GB NVME SSD");
        TableNextColumn();
        Text("Wi-Fi Adapter");
        TableNextColumn();
        Text("Yes");
        TableNextColumn();
        Text("Bluetooth");
        TableNextColumn();
        Text("Yes");

        EndTable();
    }
}

/*############################################################# Main Render Function #############################################################*/

void RenderUI() {

    const ImGuiViewport* viewport = GetMainViewport();
    SetNextWindowPos(viewport->WorkPos);
    SetNextWindowSize(viewport->WorkSize);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
    ImGuiTableFlags table_flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersH;
    ImGuiStyle& style = ImGui::GetStyle();
    style.FrameRounding = 3.0f;
    style.FrameBorderSize = 1.0f;
    Begin("Automatic Updates", nullptr, flags);

    RenderHardwareSpecs(table_flags);

    End();
}

void CleanupUI() {

}

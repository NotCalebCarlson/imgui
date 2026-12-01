#include "ui.h"
#include "imgui.h"
#include <thread>
#include <windows.h>
#include "safe_thread.hpp"
#include "counter.hpp"
#include "hwinfo/hwinfo.h"
#include "log.hpp"

using namespace ImGui;
using namespace std;

/*############################################################# Log #############################################################*/

Log application_log = Log();
void RenderLog() {
    SeparatorText("Activity Log");
    if(Button("Clear Log"))
        application_log.clear();
    PushStyleColor(ImGuiCol_ChildBg, GetStyleColorVec4(ImGuiCol_FrameBg));
    if (BeginChild("ResizableChild", ImVec2(-FLT_MIN, GetTextLineHeightWithSpacing() * 8), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeY))
        Text("%s", application_log.str().c_str());
    PopStyleColor();
    EndChild();
}

/*############################################################# Hardware Specs #############################################################*/

struct HardwareSpecs {
    Counter counter;
    string computer_model;
    vector<string> processor{"..."};
    string memory;
    string system_storage;
    string wifi_adapter;
    string bluetooth;
};

void T_RefreshSpecs(SafeThread<HardwareSpecs>* thread)
{
    application_log.append("[Hardware] Refreshing specs...\n");

    auto computer = hwinfo::computer();
    if (!computer) {
        application_log.append("[Error] Couldn't retrieve cpu info\n");
    } else {
        auto model = computer->model;
        auto data = thread->Lock();
        if (model.has_value()) {
            application_log.append(format("[Hardware] Computer Model: {}\n", model.value()));
            data->computer_model = model.value();
        } else {
            application_log.append("[Hardware] [Error] Unable to detect computer model");
            data->computer_model = "Unknown";
        }
    }

    auto cpus = hwinfo::cpus();
    if (!cpus) {
        application_log.append("[Error] Couldn't retrieve cpu info\n");
    } else {
        vector<string> temp_processors;
        for (const auto& cpu : *cpus) {
            temp_processors.push_back(cpu.model);
            application_log.append(format("[Hardware] Processor: {}\n", cpu.model));
        }
        auto data = thread->Lock();
        data->processor.clear();
        data->processor.append_range(temp_processors);
    }
    
    
    application_log.append("[Hardware] Specs refreshed\n");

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
    if (Button("Stop")) {
        thread_hardware_specs.RequestStop();
    }

    if (thread_hardware_specs.running.load()){
        auto data = thread_hardware_specs.Lock();
        ostringstream oss;
        oss << "Running for " << data->counter.update();
        SameLine();
        Text("%s", oss.str().c_str());
    }

    if (BeginTable("Hardware Specs Table", 2, table_flags))
    {   
        auto data = thread_hardware_specs.Lock();
        TableNextColumn();
        Text("Computer Model");
        TableNextColumn();
        Text("%s", data->computer_model.c_str());
        TableNextColumn();
        Text("Processor");
        TableNextColumn();
        Text("Intel i7 8th gen");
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
    ImGuiStyle& style = GetStyle();
    style.FrameRounding = 3.0f;
    style.FrameBorderSize = 1.0f;
    Begin("Automatic Updates", nullptr, flags);

    RenderHardwareSpecs(table_flags);
    RenderLog();

    End();
}

void CleanupUI() {

}

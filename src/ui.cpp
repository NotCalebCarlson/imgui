#include <format>
#include <minwindef.h>
#include <winnt.h>
#include <windows.h>
#include <winsvc.h>
#include <wlanapi.h>

#include "hwinfo/hwinfo.h"
#include "hwinfo/network.h"
#include "imgui.h"

#include "ui.h"
#include "safe_thread.hpp"
#include "counter.hpp"
#include "log.hpp"
#include "network.h"

using namespace ImGui;
using namespace std;

Log application_log;

/*############################################################# Log #############################################################*/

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
    string computer_model = "";
    vector<string> processors{""};
    string memory;
    int memory_module_count = 0;
    vector<string> storage_devices{};
    string wifi_adapter;
    bool searched_for_wifi_adapter = false;
    string bluetooth = "Not checked";
    bool searched_for_bluetooth = false;
};

void T_RefreshSpecs(SafeThread<HardwareSpecs>* thread)
{
    application_log.append("[Hardware] Refreshing specs...\n");

    auto computer = hwinfo::computer();
    if (!computer || !computer->model) {
        application_log.append("[Hardware] [Info] Computer model information unavailable\n");
    } else {
        auto model = computer->model;
        auto data = thread->Lock();
        application_log.append(format("[Hardware] Computer Model: {}\n", *model));
        data->computer_model = *model;
    }

    auto cpus = hwinfo::cpus();
    if (!cpus) {
        application_log.append("[Hardware] [Info] Processor information unavailable\n");
    } else {
        vector<string> temp_processors;
        for (const auto& cpu : *cpus) {
            if (cpu.model.length() == 0) {
                application_log.append("[Hardware] [Info] Processor model name unavailable\n");
            } else {
                temp_processors.push_back(cpu.model);
                application_log.append(format("[Hardware] Processor: {}\n", cpu.model));
            }
        }
        auto data = thread->Lock();
        data->processors.clear();
        data->processors.append_range(temp_processors);
    }

    auto memory = hwinfo::memory();
    if (!memory || !memory->modules) {
        application_log.append("[Hardware] [Info] Memory information unavailable\n");
    } else {
        auto data = thread->Lock();
        data->memory_module_count = (*memory->modules).size();
        float total_capacity = 0;
        for (auto module : *memory->modules) {
            if (!module.size) {
                application_log.append("[Hardware] [Info] Memory module size unavailable\n");
            } else {
                total_capacity += module.size.value().to(hwinfo::Bytes::unit_type::GiB);
            }
        }
        data->memory = format("{:.1f} GB", total_capacity);
        application_log.append(format("[Hardware] Memory: {}\n", data->memory));
    }

    auto storage_devices = hwinfo::disks();
    if (!storage_devices) {
        application_log.append("[Hardware] [Info] Storage device information unavailable\n");
    } else {
        auto data = thread->Lock();
        vector<string> temp_disks;
        for (auto disk : *storage_devices) {
            if (!disk.model) {
                application_log.append("[Hardware] [Info] Storage device model unavailable\n");
            } else {
                ostringstream oss;
                int points = disk.mount_points.size();
                if (points == 0) {
                    oss << "[Unmounted] ";
                } else {
                    oss << "[";
                    int current_point = 1;
                    for (auto mount : disk.mount_points) {
                        oss << mount.path;
                        if (!(current_point == points))
                            oss << ", ";
                        current_point ++;
                    }
                    oss << "] ";
                }
                oss << *disk.model << " " << disk.size.to(hwinfo::Bytes::unit_type::GiB) << " GB";
                temp_disks.push_back(oss.str());
                application_log.append(format("[Hardware] Storage: {}\n", oss.str()));
            }
        }
        data->storage_devices.clear();
        data->storage_devices.append_range(temp_disks);
    }


    {
        auto data = thread->Lock();
        data->wifi_adapter = "Checking...";
        data->searched_for_wifi_adapter = false;
    }

    if (!EnsureWlanAutoConfigRunning()) {
        auto data = thread->Lock();
        data->wifi_adapter = "Unable to check";
        data->searched_for_wifi_adapter = true;
    } else {
        HANDLE hClient = nullptr;
        DWORD dwMaxClient = 2;
        DWORD dwCurVersion = 0;
        const DWORD open_status = WlanOpenHandle(dwMaxClient, nullptr, &dwCurVersion, &hClient);
        if (open_status != ERROR_SUCCESS) {
            auto data = thread->Lock();
            data->wifi_adapter = "Unable to check";
            data->searched_for_wifi_adapter = true;
            application_log.append(format(
                "[Hardware] [Warning] Could not open a WLAN client handle (error code {})\n",
                open_status));
        } else {
            PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
            const DWORD enum_status = WlanEnumInterfaces(hClient, nullptr, &pIfList);
            auto data = thread->Lock();
            data->searched_for_wifi_adapter = true;
            if (enum_status != ERROR_SUCCESS) {
                data->wifi_adapter = "Unable to check";
                application_log.append(format(
                    "[Hardware] [Warning] Could not enumerate WLAN interfaces (error code {})\n",
                    enum_status));
            } else if (pIfList == nullptr) {
                data->wifi_adapter = "Unable to check";
                application_log.append(
                    "[Hardware] [Warning] WLAN interface enumeration returned no interface list\n");
            } else if (pIfList->dwNumberOfItems == 0) {
                data->wifi_adapter = "No";
                application_log.append("[Hardware] No WLAN interfaces were enumerated\n");
            } else {
                data->wifi_adapter = "Yes";
                application_log.append(format(
                    "[Hardware] Enumerated {} WLAN interface(s)\n",
                    pIfList->dwNumberOfItems));
            }
            if (pIfList != nullptr) WlanFreeMemory(pIfList);
            WlanCloseHandle(hClient, nullptr);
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
        if (data->processors.size() > 1) {
            Text("Processors");
        } else {
            Text("Processor");
        }
        
        TableNextColumn();
        for (auto processor : data->processors) {
            Text("%s", processor.c_str());
        }

        TableNextColumn();
        if (data->memory_module_count == 0) {
            Text("Memory");
        } else {
            Text("%s", format("Memory ({})", data->memory_module_count).c_str());
        }
        TableNextColumn();
        Text("%s", data->memory.c_str());

        TableNextColumn();
        if (data->storage_devices.size() == 0) {
            Text("System Drive");
        } else if (data->storage_devices.size() == 1) {
            Text("%s", format("System Drive ({})", data->storage_devices.size()).c_str());
        } else {
            Text("%s", format("System Drives ({})", data->storage_devices.size()).c_str());
        }
        TableNextColumn();
        for (auto drive : data->storage_devices) {
            Text("%s", drive.c_str());
        }

        TableNextColumn();
        Text("Wi-Fi Adapter");
        TableNextColumn();
        if (data->searched_for_wifi_adapter) {
            Text("%s", data->wifi_adapter.c_str());
        } else {
            Text("");
        }

        TableNextColumn();
        Text("Bluetooth");
        TableNextColumn();
        if (data->searched_for_bluetooth) {
            Text("%s", data->bluetooth.c_str());
        } else {
            Text("");
        }

        EndTable();
    }
}

/*############################################################# Main Render Function #############################################################*/

void RenderUI() {

    const ImGuiViewport* viewport = GetMainViewport();
    SetNextWindowPos(viewport->WorkPos);
    SetNextWindowSize(viewport->WorkSize);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
    ImGuiTableFlags table_flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersH | ImGuiTableFlags_SizingFixedFit;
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

#include <cfloat>
#include <format>
#include <string>

#include "imgui.h"

#include "hardware.h"
#include "log.h"
#include "update.h"
#include "ui.h"

using namespace ImGui;
using std::format;
using std::string;

ImFont *g_FontRegular = nullptr;
ImFont *g_FontLarge = nullptr;
HardwareMonitor hardware_monitor;
UpdateManager update_manager;

/*#### Activity Log ####*/

void RenderLog() {
  static bool auto_scroll = true;

  SeparatorText("Activity Log");
  if (Button("Clear Log"))
    application_log.clear();
  PushStyleColor(ImGuiCol_ChildBg, GetStyleColorVec4(ImGuiCol_FrameBg));
  if (BeginChild("ResizableChild",
                 ImVec2(-FLT_MIN, GetTextLineHeightWithSpacing() * 8),
                 ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeY)) {
    auto_scroll = GetScrollY() >= GetScrollMaxY();
    Text("%s", application_log.str().c_str());
    if (auto_scroll)
      SetScrollHereY(1.0f);
  }
  PopStyleColor();
  EndChild();
}

/*#### Hardware Specs ####*/

void RenderHardwareSpecs(ImGuiTableFlags table_flags) {

    SeparatorText("System Hardware Info");

    if (Button("Refresh Hardware Specs")) {
        hardware_monitor.start();
    }
    hardware_monitor.soft_join();

    SameLine();
    if (Button("Stop")) {
        hardware_monitor.request_stop();
    }

    if (hardware_monitor.is_running()) {
        SameLine();
        Text("Running for %s", hardware_monitor.elapsed().c_str());
    }

    if (BeginTable("Hardware Specs Table", 2, table_flags)) {
        const HardwareSpecs data = hardware_monitor.snapshot();

        TableNextColumn();
        Text("Computer Model");
        TableNextColumn();
        Text("%s", data.computer_model.c_str());

        TableNextColumn();
        if (data.processors.size() > 1) {
            Text("Processors");
        } else {
            Text("Processor");
        }

        TableNextColumn();
        for (const auto &processor : data.processors) {
            Text("%s", processor.c_str());
        }

        TableNextColumn();
        if (data.memory_module_count == 0) {
            Text("Memory");
        } else {
            Text("%s", format("Memory ({})", data.memory_module_count).c_str());
        }
        TableNextColumn();
        Text("%s", data.memory.c_str());

        TableNextColumn();
        if (data.storage_devices.empty()) {
            Text("System Drive");
        } else if (data.storage_devices.size() == 1) {
            Text("%s", format("System Drive ({})", data.storage_devices.size()).c_str());
        } else {
            Text("%s", format("System Drives ({})", data.storage_devices.size()).c_str());
        }
        TableNextColumn();
        for (const auto &drive : data.storage_devices) {
            Text("%s", drive.c_str());
        }

        TableNextColumn();
        Text("Wi-Fi Adapter");
        TableNextColumn();
        if (data.searched_for_wifi_adapter) {
            Text("%s", data.wifi_adapter.c_str());
        } else {
            Text("");
        }

        TableNextColumn();
        Text("Bluetooth");
        TableNextColumn();
        if (data.searched_for_bluetooth) {
            Text("%s", data.bluetooth.c_str());
        } else {
            Text("");
        }

        EndTable();
    }
}

/*#### Windows and Driver Updates ####*/

void RenderWindowsAndDriverUpdates() {
  SeparatorText("Windows and Driver Updates");
  const UpdateSnapshot update_state = update_manager.snapshot();
  const bool operation_in_progress =
      update_state.operation == UpdateTaskState::searching ||
      update_state.operation == UpdateTaskState::downloading ||
      update_state.operation == UpdateTaskState::installing;

  BeginDisabled(operation_in_progress);
  if (Button("Check for Updates"))
    update_manager.check_for_updates();
  EndDisabled();

  SameLine();
  BeginDisabled(update_state.operation != UpdateTaskState::ready ||
                update_state.updates.empty());
  if (Button("Install All Updates"))
    update_manager.install_all_updates();
  EndDisabled();

  SameLine();
  BeginDisabled(!operation_in_progress);
  if (Button("Cancel Updates"))
    update_manager.cancel();
  EndDisabled();

  if (operation_in_progress) {
    if (update_state.operation != UpdateTaskState::searching) {
      const std::string label = std::format("{}%", update_state.progress);
      ProgressBar(static_cast<float>(update_state.progress) / 100.0f,
                  ImVec2(-FLT_MIN, 0), label.c_str());
    }
  }

  if (!update_state.message.empty())
    TextWrapped("%s", update_state.message.c_str());
  if (!update_state.updates.empty()) {
    Text("%zu update(s) available:", update_state.updates.size());
    if (BeginChild("AvailableUpdates", ImVec2(-FLT_MIN, 100),
                   ImGuiChildFlags_Borders)) {
      for (const auto &title : update_state.updates)
        BulletText("%s", title.c_str());
    }
    EndChild();
  }
}

/*#### Main Render Function ####*/

void RenderUI() {

    const ImGuiViewport *viewport = GetMainViewport();
    SetNextWindowPos(viewport->WorkPos);
    SetNextWindowSize(viewport->WorkSize);
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
    ImGuiTableFlags table_flags =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersH | ImGuiTableFlags_SizingFixedFit;
    ImGuiStyle &style = GetStyle();
    style.FrameRounding = 3.0f;
    style.FrameBorderSize = 1.0f;
    Begin("Automatic Updates", nullptr, flags);

    RenderHardwareSpecs(table_flags);
    RenderWindowsAndDriverUpdates();
    RenderLog();

    End();
}

void CleanupUI() {}

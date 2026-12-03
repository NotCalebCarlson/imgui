#include <cfloat>
#include <format>
#include <string>

#include "imgui.h"

#include "hardware.h"
#include "log.h"
#include "ui.h"
#include "update.h"

using namespace ImGui;
using std::format;
using std::string;

ImFont *g_FontRegular = nullptr;
ImFont *g_FontLarge = nullptr;
HardwareMonitor hardware_monitor;
UpdateManager update_manager;
bool fake_mode = false;

HardwareSpecs SimulatedHardwareSpecs() {
  HardwareSpecs specs;
  specs.computer_model = "Contoso Virtual Workstation";
  specs.processors = {"Intel(R) Core(TM) i7-12700K CPU @ 3.60GHz"};
  specs.memory = "32.0 GB";
  specs.memory_module_count = 2;
  specs.storage_devices = {"[C:\\] NVMe Virtual Disk 1024.0 GB"};
  specs.wifi_adapter = "Yes";
  specs.searched_for_wifi_adapter = true;
  specs.bluetooth = "Yes";
  specs.searched_for_bluetooth = true;
  return specs;
}

void StartAutomaticTasks(const StartupOptions &options) {
  fake_mode = options.fake_mode;
  update_manager.set_fake_mode(fake_mode);
  if (fake_mode) {
    application_log.append(
        "[Startup] Fake mode enabled; showing simulated hardware and updates.\n");
    update_manager.check_for_updates(options.auto_update_download_install);
    return;
  }

  application_log.append("[Startup] Starting hardware detection.\n");
  hardware_monitor.start();

  if (options.auto_update_download_install) {
    application_log.append(
        "[Startup] Automatically checking for and installing updates.\n");
    update_manager.check_for_updates(true);
  }
}

/*#### Activity Log ####*/

void RenderLog() {
  static bool auto_scroll = true;

  Dummy(ImVec2(0, GetTextLineHeightWithSpacing() * 0.5f));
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

void RenderHardwareSpecs(ImGuiTableFlags table_flags, bool use_fake_data) {

    Dummy(ImVec2(0, GetTextLineHeightWithSpacing() * 0.5f));
    SeparatorText("System Hardware Info");

    BeginDisabled(use_fake_data);
    if (Button("Refresh Hardware Specs")) {
        hardware_monitor.start();
    }
    EndDisabled();
    hardware_monitor.soft_join();

    SameLine();
    BeginDisabled(use_fake_data);
    if (Button("Stop")) {
        hardware_monitor.request_stop();
    }
    EndDisabled();

    if (hardware_monitor.is_running()) {
        SameLine();
        Text("Running for %s", hardware_monitor.elapsed().c_str());
    }

    if (BeginTable("Hardware Specs Table", 2, table_flags)) {
        const HardwareSpecs data =
            use_fake_data ? SimulatedHardwareSpecs() : hardware_monitor.snapshot();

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
  Dummy(ImVec2(0, GetTextLineHeightWithSpacing() * 0.5f));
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

  if (!update_state.accepted_eulas.empty()) {
    SameLine();
    if (Button("View EULAs"))
      OpenPopup("Accepted Update EULAs");
  }

  if (operation_in_progress) {
    SameLine();
    Text("Running for %s", update_manager.elapsed().c_str());
  }

  if (operation_in_progress) {
    if (update_state.operation != UpdateTaskState::searching) {
      const std::string label = std::format("{}%", update_state.progress);
      ProgressBar(static_cast<float>(update_state.progress) / 100.0f,
                  ImVec2(-FLT_MIN, 0), label.c_str());
    }
  }

  std::string status = update_state.message;
  const std::size_t update_count = update_state.updates.size();
  const std::string update_count_text =
      std::format("{} update{}", update_count, update_count == 1 ? "" : "s");
  switch (update_state.operation) {
  case UpdateTaskState::ready:
    status = std::format("{} available", update_count_text);
    break;
  case UpdateTaskState::downloading:
    status = std::format("Downloading {}...", update_count_text);
    break;
  case UpdateTaskState::installing:
    status = std::format("Installing {}...", update_count_text);
    break;
  default:
    break;
  }
  if (!status.empty())
    TextWrapped("%s", status.c_str());
  if (!update_state.updates.empty()) {
    if (BeginChild("AvailableUpdates", ImVec2(0, 150),
                   ImGuiChildFlags_Borders)) {
      if (BeginTable("UpdateProgress", 2,
                     ImGuiTableFlags_SizingStretchProp |
                         ImGuiTableFlags_BordersInnerV)) {
        TableSetupColumn("Download", ImGuiTableColumnFlags_WidthFixed, 200.0f);
        TableSetupColumn("Update", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        for (std::size_t index = 0; index < update_state.updates.size();
             ++index) {
          const int progress = index < update_state.download_progress.size()
                                   ? update_state.download_progress[index]
                                   : 0;
          TableNextRow();
          TableNextColumn();
          PushID(static_cast<int>(index));
          const bool waiting_for_progress =
              update_state.operation == UpdateTaskState::downloading &&
              progress == 0;
          const std::string label = waiting_for_progress
                                        ? "Waiting..."
                                        : (update_state.operation ==
                                                   UpdateTaskState::downloading
                                               ? std::format("{}%", progress)
                                               : (progress == 100
                                                      ? "Downloaded"
                                                      : "Not started"));
          const float fraction = waiting_for_progress
                                     ? -1.0f * static_cast<float>(GetTime())
                                     : static_cast<float>(progress) / 100.0f;
          ProgressBar(fraction, ImVec2(-FLT_MIN, 0), label.c_str());
          PopID();
          TableNextColumn();
          TextUnformatted(update_state.updates[index].c_str());
        }
        EndTable();
      }
    }
    EndChild();
  }

  SetNextWindowSize(ImVec2(600, 450), ImGuiCond_FirstUseEver);
  if (BeginPopupModal("Accepted Update EULAs", nullptr,
                      ImGuiWindowFlags_NoSavedSettings)) {
    if (BeginChild("AcceptedEulaText", ImVec2(0, -GetFrameHeightWithSpacing()),
                   ImGuiChildFlags_Borders)) {
      for (std::size_t index = 0; index < update_state.accepted_eulas.size();
           ++index) {
        const auto &eula = update_state.accepted_eulas[index];
        TextWrapped("%s", eula.title.c_str());
        TextWrapped("%s", eula.text.c_str());
        if (index + 1 < update_state.accepted_eulas.size())
          Separator();
      }
    }
    EndChild();
    if (Button("Close"))
      CloseCurrentPopup();
    EndPopup();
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
    style.WindowBorderSize = 0.0f;
    style.FrameRounding = 3.0f;
    style.FrameBorderSize = 1.0f;
    Begin("Automatic Updates", nullptr, flags);

    if (fake_mode) {
        TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f),
                    "SIMULATION MODE - sample data only; no real updates are applied.");
    }

    RenderHardwareSpecs(table_flags, fake_mode);
    RenderWindowsAndDriverUpdates();
    RenderLog();

    End();
}

void CleanupUI() {}

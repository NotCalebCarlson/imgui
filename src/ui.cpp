#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cstdint>
#include <format>
#include <string>

#include "imgui.h"

#include "activation.h"
#include "activity.h"
#include "auto_resume.h"
#include "hardware.h"
#include "log.h"
#include "ui.h"
#include "update.h"

using namespace ImGui;
using std::format;
using std::string;

ImFont *g_FontRegular = nullptr;
ImFont *g_FontLarge = nullptr;
float g_UiScale = kDefaultUiScale;
HardwareMonitor hardware_monitor;
UpdateManager update_manager;
ActivationManager activation_manager;
SystemActivityMonitor activity_monitor;
bool fake_mode = false;
StartupOptions g_startup_options;

namespace {

constexpr int kRebootCountdownSeconds = 10;
constexpr int kMaxMdtWaitSeconds = 30;

inline float ScalePx(float pixels) { return pixels * g_UiScale; }

// Neutral dark-slate palette with clear semantic accents.
constexpr ImVec4 kColWindowBg{0.086f, 0.094f, 0.114f, 1.0f};
constexpr ImVec4 kColCardBg{0.114f, 0.125f, 0.157f, 1.0f};
constexpr ImVec4 kColInsetBg{0.098f, 0.108f, 0.135f, 1.0f};
constexpr ImVec4 kColBorder{0.188f, 0.212f, 0.267f, 1.0f};
constexpr ImVec4 kColText{0.910f, 0.925f, 0.957f, 1.0f};
constexpr ImVec4 kColTextMuted{0.560f, 0.600f, 0.680f, 1.0f};

constexpr ImVec4 kColBlue{0.231f, 0.510f, 0.965f, 1.0f};
constexpr ImVec4 kColBlueHover{0.310f, 0.573f, 0.980f, 1.0f};
constexpr ImVec4 kColBlueActive{0.165f, 0.412f, 0.863f, 1.0f};

constexpr ImVec4 kColAmber{0.961f, 0.620f, 0.043f, 1.0f};
constexpr ImVec4 kColAmberHover{0.980f, 0.690f, 0.145f, 1.0f};
constexpr ImVec4 kColAmberActive{0.835f, 0.518f, 0.024f, 1.0f};

constexpr ImVec4 kColGreen{0.133f, 0.773f, 0.369f, 1.0f};
constexpr ImVec4 kColRed{0.937f, 0.267f, 0.267f, 1.0f};
constexpr ImVec4 kColRedHover{0.960f, 0.365f, 0.365f, 1.0f};
constexpr ImVec4 kColRedActive{0.800f, 0.180f, 0.180f, 1.0f};

bool g_reboot_flow_handled = false;
bool g_countdown_active = false;
bool g_waiting_for_mdt = false;
bool g_mdt_wait_logged = false;
bool g_reboot_triggered = false;
bool g_cleanup_done = false;
bool g_should_quit = false;
std::chrono::steady_clock::time_point g_countdown_start;
std::chrono::steady_clock::time_point g_mdt_wait_start;
std::string g_reboot_error;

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

void ResetRebootFlow() {
  g_reboot_flow_handled = false;
  g_countdown_active = false;
  g_waiting_for_mdt = false;
  g_mdt_wait_logged = false;
  g_reboot_triggered = false;
  g_reboot_error.clear();
}

void ExecuteAutoReboot() {
  AutoResumeConfig config;
  config.username = g_startup_options.auto_logon_user;
  config.password = g_startup_options.auto_logon_password;
  config.preserve_existing_password =
      g_startup_options.auto_resume &&
      !g_startup_options.has_auto_logon_password;
  config.next_reboot_count = g_startup_options.reboot_count + 1;
  config.max_reboots = g_startup_options.max_reboots;
  config.auto_exit = g_startup_options.auto_exit;
  config.auto_activate = g_startup_options.auto_activate_windows;
  config.fake_mode = g_startup_options.fake_mode;

  std::string error;
  if (PrepareAndTriggerAutoReboot(config, error)) {
    g_countdown_active = false;
    g_waiting_for_mdt = false;
    g_reboot_triggered = true;
    if (!g_startup_options.fake_mode)
      g_should_quit = true;
    return;
  }

  g_countdown_active = false;
  g_waiting_for_mdt = false;
  g_reboot_error = error;
  application_log.append(std::format("[AutoResume] [Error] {}\n", error));
  if (g_startup_options.auto_resume) {
    CleanupAutoResume(g_startup_options.fake_mode);
    g_cleanup_done = true;
  }
}

void UpdateRebootFlow(const UpdateSnapshot &update_state) {
  if (!g_reboot_flow_handled) {
    if (update_state.operation == UpdateTaskState::completed) {
      g_reboot_flow_handled = true;
      if (update_state.reboot_required) {
        if (g_startup_options.auto_reboot) {
          if (g_startup_options.reboot_count >= g_startup_options.max_reboots) {
            g_reboot_error = std::format(
                "Maximum automatic reboot limit ({}) reached; stopping "
                "auto-reboot.",
                g_startup_options.max_reboots);
            application_log.append(
                std::format("[AutoResume] [Error] {}\n", g_reboot_error));
            if (g_startup_options.auto_resume) {
              CleanupAutoResume(g_startup_options.fake_mode);
              g_cleanup_done = true;
            }
          } else {
            g_countdown_active = true;
            g_countdown_start = std::chrono::steady_clock::now();
            application_log.append(std::format(
                "[AutoResume] Restart required; rebooting automatically in {} "
                "seconds (reboot {}/{}).\n",
                kRebootCountdownSeconds, g_startup_options.reboot_count + 1,
                g_startup_options.max_reboots));
          }
        }
      } else {
        if (g_startup_options.auto_resume) {
          CleanupAutoResume(g_startup_options.fake_mode);
          g_cleanup_done = true;
        }
        if (g_startup_options.auto_exit)
          g_should_quit = true;
      }
    } else if (update_state.operation == UpdateTaskState::failed ||
               update_state.operation == UpdateTaskState::cancelled) {
      g_reboot_flow_handled = true;
      if (g_startup_options.auto_resume) {
        CleanupAutoResume(g_startup_options.fake_mode);
        g_cleanup_done = true;
      }
    }
  }

  if (!g_countdown_active)
    return;

  if (g_waiting_for_mdt) {
    const auto waited = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - g_mdt_wait_start)
                            .count();
    if (!IsMdtCleanupInProgress() || waited >= kMaxMdtWaitSeconds) {
      if (IsMdtCleanupInProgress()) {
        application_log.append(
            "[AutoResume] [Warning] C:\\MININT is still present after 30s; "
            "proceeding with reboot.\n");
      }
      ExecuteAutoReboot();
    }
    return;
  }

  const auto elapsed =
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::steady_clock::now() - g_countdown_start)
          .count();
  if (elapsed >= kRebootCountdownSeconds) {
    if (!g_startup_options.fake_mode && IsMdtCleanupInProgress()) {
      g_waiting_for_mdt = true;
      g_mdt_wait_start = std::chrono::steady_clock::now();
      if (!g_mdt_wait_logged) {
        g_mdt_wait_logged = true;
        application_log.append(
            "[AutoResume] Waiting for MDT cleanup (C:\\MININT) to finish "
            "before rebooting...\n");
      }
      return;
    }
    ExecuteAutoReboot();
  }
}

bool ColoredButton(const char *label, const ImVec4 &base, const ImVec4 &hover,
                   const ImVec4 &active) {
  PushStyleColor(ImGuiCol_Button, base);
  PushStyleColor(ImGuiCol_ButtonHovered, hover);
  PushStyleColor(ImGuiCol_ButtonActive, active);
  const bool clicked = Button(label);
  PopStyleColor(3);
  return clicked;
}

float MeasureButtonWidth(const char *label) {
  return CalcTextSize(label).x + GetStyle().FramePadding.x * 2.0f;
}

std::string FormatBytes(std::uint64_t bytes) {
  constexpr double kKb = 1024.0;
  constexpr double kMb = kKb * 1024.0;
  constexpr double kGb = kMb * 1024.0;
  const double value = static_cast<double>(bytes);
  if (value >= kGb)
    return std::format("{:.1f} GB", value / kGb);
  if (value >= kMb)
    return std::format("{:.1f} MB", value / kMb);
  if (value >= kKb)
    return std::format("{:.0f} KB", value / kKb);
  return std::format("{} B", bytes);
}

std::string FormatTransferRate(double bytes_per_sec) {
  constexpr double kKb = 1024.0;
  constexpr double kMb = kKb * 1024.0;
  constexpr double kGb = kMb * 1024.0;
  if (bytes_per_sec >= kGb)
    return std::format("{:.2f} GB/s", bytes_per_sec / kGb);
  if (bytes_per_sec >= kMb)
    return std::format("{:.1f} MB/s", bytes_per_sec / kMb);
  if (bytes_per_sec >= kKb)
    return std::format("{:.0f} KB/s", bytes_per_sec / kKb);
  return std::format("{:.0f} B/s", bytes_per_sec);
}

void RenderActivitySparklines(const ActivitySnapshot &activity) {
  PushStyleVar(ImGuiStyleVar_CellPadding,
               ImVec2(GetStyle().CellPadding.x, ScalePx(2.0f)));
  if (!BeginTable("ActivitySparklines", 2, ImGuiTableFlags_SizingStretchSame)) {
    PopStyleVar();
    return;
  }

  TableNextRow();
  TableNextColumn();
  PushStyleColor(ImGuiCol_Text, kColTextMuted);
  TextUnformatted("Net Down:");
  PopStyleColor();
  SameLine();
  const std::string rate_text =
      FormatTransferRate(activity.download_bytes_per_sec);
  TextColored(activity.download_bytes_per_sec >= 1024.0 ? kColBlue
                                                        : kColTextMuted,
              "%s", rate_text.c_str());

  TableNextColumn();
  PushStyleColor(ImGuiCol_Text, kColTextMuted);
  TextUnformatted("CPU:");
  PopStyleColor();
  SameLine();
  TextColored(activity.cpu_percent >= 5.0f ? kColGreen : kColTextMuted,
              "%.0f%%", activity.cpu_percent);

  TableNextRow();
  TableNextColumn();
  const float net_scale_max =
      std::max(1.0f, activity.peak_download_mbps * 1.15f);
  PushStyleColor(ImGuiCol_FrameBg, kColInsetBg);
  PushStyleColor(ImGuiCol_PlotLines, kColBlue);
  PushStyleColor(ImGuiCol_PlotLinesHovered, kColBlueHover);
  PlotLines("##NetDownSparkline", activity.download_mbps_history.data(),
            static_cast<int>(ActivitySnapshot::kHistorySize),
            static_cast<int>(activity.history_offset), nullptr, 0.0f,
            net_scale_max, ImVec2(-FLT_MIN, ScalePx(26.0f)));
  PopStyleColor(3);
  if (IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
    SetTooltip("System network download throughput (last 30s)\nPeak: %.1f MB/s",
               activity.peak_download_mbps);
  }

  TableNextColumn();
  PushStyleColor(ImGuiCol_FrameBg, kColInsetBg);
  PushStyleColor(ImGuiCol_PlotLines, kColGreen);
  PushStyleColor(ImGuiCol_PlotLinesHovered, kColGreen);
  PlotLines("##CpuSparkline", activity.cpu_percent_history.data(),
            static_cast<int>(ActivitySnapshot::kHistorySize),
            static_cast<int>(activity.history_offset), nullptr, 0.0f, 100.0f,
            ImVec2(-FLT_MIN, ScalePx(26.0f)));
  PopStyleColor(3);
  if (IsItemHovered(ImGuiHoveredFlags_DelayShort))
    SetTooltip("Overall CPU utilization across all cores (last 30s)");

  EndTable();
  PopStyleVar();
}

ImVec4 WithAlpha(const ImVec4 &color, float alpha) {
  return ImVec4(color.x, color.y, color.z, alpha);
}

ImVec2 BadgePadding() { return ImVec2(ScalePx(10.0f), ScalePx(4.0f)); }

ImVec2 MeasureStatusBadge(const char *label) {
  const ImVec2 text_size = CalcTextSize(label);
  const ImVec2 pad = BadgePadding();
  return ImVec2(text_size.x + pad.x * 2.0f, text_size.y + pad.y * 2.0f);
}

void DrawStatusBadge(const char *label, const ImVec4 &accent) {
  const ImVec2 pad = BadgePadding();
  const ImVec2 pos = GetCursorScreenPos();
  const ImVec2 size = MeasureStatusBadge(label);

  Dummy(size);
  ImDrawList *draw = GetWindowDrawList();
  draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                      ColorConvertFloat4ToU32(WithAlpha(accent, 0.16f)),
                      size.y * 0.5f);
  draw->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                ColorConvertFloat4ToU32(WithAlpha(accent, 0.45f)),
                size.y * 0.5f);
  draw->AddText(ImVec2(pos.x + pad.x, pos.y + pad.y),
                ColorConvertFloat4ToU32(accent), label);
}

struct HeaderStatus {
  const char *label;
  ImVec4 color;
};

HeaderStatus GetHeaderStatus(const UpdateSnapshot &state) {
  if (g_countdown_active || g_waiting_for_mdt ||
      (state.operation == UpdateTaskState::completed && state.reboot_required))
    return {"Restart Required", kColAmber};

  switch (state.operation) {
  case UpdateTaskState::searching:
    return {"Checking", kColBlue};
  case UpdateTaskState::ready:
    return {"Updates Available", kColBlue};
  case UpdateTaskState::downloading:
    return {"Downloading", kColBlue};
  case UpdateTaskState::installing:
    return {"Installing", kColBlue};
  case UpdateTaskState::completed:
    return {"Up to Date", kColGreen};
  case UpdateTaskState::cancelled:
    return {"Cancelled", kColTextMuted};
  case UpdateTaskState::failed:
    return {"Error", kColRed};
  case UpdateTaskState::idle:
  default:
    return {"Ready", kColTextMuted};
  }
}

void RenderHeader(const UpdateSnapshot &update_state) {
  const ImGuiStyle &style = GetStyle();
  const HeaderStatus status = GetHeaderStatus(update_state);
  const char *sim_label = "SIMULATION";

  const ImVec2 status_size = MeasureStatusBadge(status.label);
  const float sim_width =
      fake_mode ? (MeasureStatusBadge(sim_label).x + style.ItemSpacing.x)
                : 0.0f;
  const float total_badges_width = status_size.x + sim_width;
  const float log_btn_width = MeasureButtonWidth("Activity Log");
  const float total_right_width =
      log_btn_width + style.ItemSpacing.x + total_badges_width;

  const float start_y = GetCursorPosY();
  if (g_FontLarge != nullptr)
    PushFont(g_FontLarge);
  TextUnformatted("Driver & Windows Updater");
  const float title_right_x = GetItemRectMax().x - GetWindowPos().x;
  if (g_FontLarge != nullptr)
    PopFont();

  const float title_height =
      g_FontLarge != nullptr ? g_FontLarge->FontSize : GetTextLineHeight();
  const float controls_height = std::max(GetFrameHeight(), status_size.y);
  const bool fits_on_same_line =
      GetWindowContentRegionMax().x - (title_right_x + style.ItemSpacing.x) >=
      total_right_width;

  const float controls_start_y =
      fits_on_same_line ? start_y
                        : (start_y + title_height + ScalePx(4.0f));
  const float row_height =
      fits_on_same_line ? std::max(title_height, controls_height)
                        : controls_height;
  const float controls_x =
      std::max(GetStyle().WindowPadding.x,
               GetWindowContentRegionMax().x - total_right_width);
  const float button_y =
      controls_start_y + std::max(0.0f, (row_height - GetFrameHeight()) * 0.5f);
  const float badge_y =
      controls_start_y + std::max(0.0f, (row_height - status_size.y) * 0.5f);

  SetCursorPos(ImVec2(controls_x, button_y));
  const bool has_error =
      update_state.operation == UpdateTaskState::failed ||
      !g_reboot_error.empty();
  if (has_error
          ? ColoredButton("Activity Log", kColRed, kColRedHover, kColRedActive)
          : Button("Activity Log")) {
    OpenPopup("Activity Log");
  }

  SetCursorPos(ImVec2(controls_x + log_btn_width + style.ItemSpacing.x, badge_y));
  if (fake_mode) {
    DrawStatusBadge(sim_label, kColAmber);
    SameLine(0.0f, style.ItemSpacing.x);
    SetCursorPosY(badge_y);
  }
  DrawStatusBadge(status.label, status.color);
  SetCursorPosY(controls_start_y + row_height + ScalePx(6.0f));

  static bool auto_scroll_log = true;
  bool log_modal_open = true;
  SetNextWindowSize(ImVec2(ScalePx(720.0f), ScalePx(520.0f)),
                    ImGuiCond_FirstUseEver);
  SetNextWindowSizeConstraints(ImVec2(ScalePx(440.0f), ScalePx(320.0f)),
                               ImVec2(FLT_MAX, FLT_MAX));
  if (BeginPopupModal("Activity Log", &log_modal_open,
                      ImGuiWindowFlags_NoSavedSettings)) {
    const std::string log_text = application_log.str();
    const std::string log_path = application_log.file_path();
    if (!log_path.empty()) {
      PushStyleColor(ImGuiCol_Text, kColTextMuted);
      Text("Log file: %s", log_path.c_str());
      PopStyleColor();
    }
    PushStyleColor(ImGuiCol_ChildBg, kColInsetBg);
    if (BeginChild("LogScroll", ImVec2(0, -GetFrameHeightWithSpacing()),
                   ImGuiChildFlags_Borders,
                   ImGuiWindowFlags_HorizontalScrollbar)) {
      const char *begin = log_text.data();
      const char *end = begin + log_text.size();
      while (end > begin && (end[-1] == '\n' || end[-1] == '\r'))
        --end;
      TextUnformatted(begin, end);
      if (auto_scroll_log)
        SetScrollHereY(1.0f);
    }
    EndChild();
    PopStyleColor();

    Checkbox("Auto-scroll", &auto_scroll_log);
    const float actions_width =
        MeasureButtonWidth("Copy") + style.ItemSpacing.x +
        MeasureButtonWidth("Clear") + style.ItemSpacing.x +
        MeasureButtonWidth("Close");
    const float actions_x = GetWindowContentRegionMax().x - actions_width;
    if (GetContentRegionAvail().x >= actions_width + style.ItemSpacing.x)
      SameLine(std::max(GetCursorPosX(), actions_x));
    if (Button("Copy"))
      SetClipboardText(log_text.c_str());
    SameLine();
    if (Button("Clear"))
      application_log.clear();
    SameLine();
    if (Button("Close"))
      CloseCurrentPopup();
    EndPopup();
  }
}

void RenderSpecRow(const char *label, const std::string &value,
                   bool pending = false) {
  TableNextRow();
  TableNextColumn();
  PushStyleColor(ImGuiCol_Text, kColTextMuted);
  TextUnformatted(label);
  PopStyleColor();

  TableNextColumn();
  if (pending && value.empty()) {
    PushStyleColor(ImGuiCol_Text, kColTextMuted);
    TextUnformatted("Detecting...");
    PopStyleColor();
  } else {
    TextUnformatted(value.c_str());
  }
}

void RenderHardwareSpecs(bool use_fake_data) {
  PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
  const bool open =
      BeginChild("HardwareCard", ImVec2(-FLT_MIN, 0.0f),
                 ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
  PopStyleColor();

  if (open) {
    const bool running = hardware_monitor.is_running();
    hardware_monitor.soft_join();

    AlignTextToFramePadding();
    TextUnformatted("System Hardware");
    if (running) {
      SameLine();
      PushStyleColor(ImGuiCol_Text, kColTextMuted);
      Text("(%s)", hardware_monitor.elapsed().c_str());
      PopStyleColor();
    }

    const char *action_label = running ? "Stop" : "Refresh";
    const float button_width = MeasureButtonWidth(action_label);
    const float target_x = GetWindowContentRegionMax().x - button_width;
    if (GetContentRegionAvail().x > button_width + GetStyle().ItemSpacing.x)
      SameLine(std::max(GetCursorPosX(), target_x));
    BeginDisabled(use_fake_data);
    if (running) {
      if (ColoredButton(action_label, kColRed, kColRedHover, kColRedActive))
        hardware_monitor.request_stop();
    } else {
      if (Button(action_label)) {
        hardware_monitor.start();
        activation_manager.check_status(
            g_startup_options.auto_activate_windows);
      }
    }
    EndDisabled();

    Spacing();
    const ImGuiTableFlags table_flags =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;
    if (BeginTable("HardwareSpecsTable", 2, table_flags)) {
      TableSetupColumn("Property", ImGuiTableColumnFlags_WidthFixed,
                       ScalePx(160.0f));
      TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 1.0f);

      const HardwareSpecs data =
          use_fake_data ? SimulatedHardwareSpecs() : hardware_monitor.snapshot();

      RenderSpecRow("Computer Model", data.computer_model, running);

      TableNextRow();
      TableNextColumn();
      PushStyleColor(ImGuiCol_Text, kColTextMuted);
      TextUnformatted(data.processors.size() > 1 ? "Processors" : "Processor");
      PopStyleColor();
      TableNextColumn();
      for (const auto &processor : data.processors) {
        if (processor.empty() && running) {
          PushStyleColor(ImGuiCol_Text, kColTextMuted);
          TextUnformatted("Detecting...");
          PopStyleColor();
        } else {
          TextUnformatted(processor.c_str());
        }
      }

      const std::string memory_label =
          data.memory_module_count == 0
              ? "Memory"
              : format("Memory ({})", data.memory_module_count);
      RenderSpecRow(memory_label.c_str(), data.memory, running);

      TableNextRow();
      TableNextColumn();
      PushStyleColor(ImGuiCol_Text, kColTextMuted);
      if (data.storage_devices.empty())
        TextUnformatted("System Drive");
      else if (data.storage_devices.size() == 1)
        Text("System Drive (1)");
      else
        Text("System Drives (%zu)", data.storage_devices.size());
      PopStyleColor();
      TableNextColumn();
      if (data.storage_devices.empty() && running) {
        PushStyleColor(ImGuiCol_Text, kColTextMuted);
        TextUnformatted("Detecting...");
        PopStyleColor();
      } else {
        for (const auto &drive : data.storage_devices)
          TextUnformatted(drive.c_str());
      }

      RenderSpecRow("Wi-Fi Adapter",
                    data.searched_for_wifi_adapter ? data.wifi_adapter : "",
                    running);
      RenderSpecRow("Bluetooth",
                    data.searched_for_bluetooth ? data.bluetooth : "", running);

      const ActivationSnapshot activation = activation_manager.snapshot();
      TableNextRow();
      TableNextColumn();
      PushStyleColor(ImGuiCol_Text, kColTextMuted);
      TextUnformatted("Windows Activation");
      PopStyleColor();
      TableNextColumn();
      ImVec4 activation_color = kColTextMuted;
      if (activation.state == ActivationState::activated)
        activation_color = kColGreen;
      else if (activation.state == ActivationState::not_activated)
        activation_color = kColAmber;
      else if (activation.state == ActivationState::error)
        activation_color = kColRed;

      std::string activation_label = activation.status_text;
      if (!activation.edition.empty())
        activation_label += " (" + activation.edition + ")";
      TextColored(activation_color, "%s", activation_label.c_str());
      if (activation.state == ActivationState::not_activated ||
          activation.state == ActivationState::error) {
        SameLine();
        if (SmallButton("Activate"))
          activation_manager.activate();
      }

      EndTable();
    }
  }
  EndChild();
}

void RenderRebootBanner(const UpdateSnapshot &update_state) {
  const bool show_manual_reboot =
      !g_countdown_active &&
      update_state.operation == UpdateTaskState::completed &&
      update_state.reboot_required && !g_reboot_triggered;

  if (!g_countdown_active && !show_manual_reboot && !g_cleanup_done &&
      g_reboot_error.empty()) {
    return;
  }

  Spacing();
  if (g_countdown_active || show_manual_reboot) {
    PushStyleColor(ImGuiCol_ChildBg, WithAlpha(kColAmber, 0.12f));
    PushStyleColor(ImGuiCol_Border, WithAlpha(kColAmber, 0.55f));
    BeginChild("RebootBanner", ImVec2(-FLT_MIN, 0.0f),
               ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    PopStyleColor(2);

    if (g_countdown_active) {
      if (g_waiting_for_mdt) {
        const auto waited = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - g_mdt_wait_start)
                .count());
        TextColored(kColAmber,
                    "Waiting for MDT cleanup (C:\\MININT) before rebooting "
                    "(%ds)...",
                    std::max(0, kMaxMdtWaitSeconds - waited));
      } else {
        const auto elapsed = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - g_countdown_start)
                .count());
        TextColored(kColAmber,
                    "Restarting in %ds to continue updates (reboot %d/%d)...",
                    std::max(0, kRebootCountdownSeconds - elapsed),
                    g_startup_options.reboot_count + 1,
                    g_startup_options.max_reboots);
      }
      if (ColoredButton("Reboot Now", kColAmber, kColAmberHover,
                        kColAmberActive))
        ExecuteAutoReboot();
      SameLine();
      if (Button("Cancel Reboot")) {
        g_countdown_active = false;
        g_waiting_for_mdt = false;
        application_log.append("[AutoResume] Automatic reboot cancelled.\n");
        if (g_startup_options.auto_resume) {
          CleanupAutoResume(g_startup_options.fake_mode);
          g_cleanup_done = true;
        }
      }
    } else {
      TextColored(kColAmber,
                  "A system restart is required to finish installing updates.");
      if (ColoredButton("Restart Computer", kColAmber, kColAmberHover,
                        kColAmberActive)) {
        if (g_startup_options.fake_mode) {
          application_log.append(
              "[AutoResume] [Fake mode] Would restart the computer now.\n");
          g_reboot_triggered = true;
        } else {
          std::string error;
          if (!TriggerSystemReboot(error)) {
            g_reboot_error = error;
            application_log.append(
                std::format("[AutoResume] [Error] {}\n", error));
          } else {
            g_reboot_triggered = true;
            g_should_quit = true;
          }
        }
      }
    }
    EndChild();
  }

  if (g_cleanup_done) {
    Spacing();
    PushStyleColor(ImGuiCol_ChildBg, WithAlpha(kColGreen, 0.12f));
    PushStyleColor(ImGuiCol_Border, WithAlpha(kColGreen, 0.45f));
    BeginChild("CleanupBanner", ImVec2(-FLT_MIN, 0.0f),
               ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    PopStyleColor(2);
    TextColored(kColGreen,
                "Auto-resume task and AutoAdminLogon have been cleaned up.");
    EndChild();
  }

  if (!g_reboot_error.empty()) {
    Spacing();
    PushStyleColor(ImGuiCol_ChildBg, WithAlpha(kColRed, 0.12f));
    PushStyleColor(ImGuiCol_Border, WithAlpha(kColRed, 0.55f));
    BeginChild("RebootErrorBanner", ImVec2(-FLT_MIN, 0.0f),
               ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    PopStyleColor(2);
    TextColored(kColRed, "Reboot error: %s", g_reboot_error.c_str());
    EndChild();
  }
}

void RenderWindowsAndDriverUpdates(const UpdateSnapshot &update_state,
                                   const ActivitySnapshot &activity) {
  const bool operation_in_progress =
      update_state.operation == UpdateTaskState::searching ||
      update_state.operation == UpdateTaskState::downloading ||
      update_state.operation == UpdateTaskState::installing;
  const bool can_install = update_state.operation == UpdateTaskState::ready &&
                           !update_state.updates.empty();

  PushStyleColor(ImGuiCol_ChildBg, kColCardBg);
  const bool open = BeginChild("UpdatesCard", ImVec2(-FLT_MIN, -FLT_MIN),
                               ImGuiChildFlags_Borders);
  PopStyleColor();

  if (open) {
    AlignTextToFramePadding();
    TextUnformatted("Windows & Driver Updates");
    if (operation_in_progress) {
      SameLine();
      PushStyleColor(ImGuiCol_Text, kColTextMuted);
      Text("(%s)", update_manager.elapsed().c_str());
      PopStyleColor();
    }

    // Right-aligned contextual action toolbar (wraps below title if narrow).
    const ImGuiStyle &style = GetStyle();
    float toolbar_width = 0.0f;
    if (operation_in_progress) {
      toolbar_width += MeasureButtonWidth("Cancel");
    } else if (can_install) {
      toolbar_width += MeasureButtonWidth("Re-check") + style.ItemSpacing.x +
                       MeasureButtonWidth("Install All");
    } else {
      toolbar_width += MeasureButtonWidth("Check for Updates");
    }
    if (!update_state.accepted_eulas.empty())
      toolbar_width += style.ItemSpacing.x + MeasureButtonWidth("View EULAs");

    const float target_toolbar_x =
        GetWindowContentRegionMax().x - toolbar_width;
    if (GetContentRegionAvail().x >= toolbar_width + style.ItemSpacing.x) {
      SameLine(std::max(GetCursorPosX(), target_toolbar_x));
    }

    if (operation_in_progress) {
      if (ColoredButton("Cancel", kColRed, kColRedHover, kColRedActive))
        update_manager.cancel();
    } else if (can_install) {
      if (Button("Re-check")) {
        ResetRebootFlow();
        update_manager.check_for_updates();
      }
      SameLine();
      if (ColoredButton("Install All", kColBlue, kColBlueHover,
                        kColBlueActive)) {
        ResetRebootFlow();
        update_manager.install_all_updates();
      }
    } else {
      if (ColoredButton("Check for Updates", kColBlue, kColBlueHover,
                        kColBlueActive)) {
        ResetRebootFlow();
        update_manager.check_for_updates();
      }
    }
    if (!update_state.accepted_eulas.empty()) {
      SameLine();
      if (Button("View EULAs"))
        OpenPopup("Accepted Update EULAs");
    }

    Spacing();
    if (operation_in_progress) {
      PushStyleColor(ImGuiCol_PlotHistogram, kColBlue);
      if (update_state.operation == UpdateTaskState::searching) {
        ProgressBar(-1.0f * static_cast<float>(GetTime()),
                    ImVec2(-FLT_MIN, ScalePx(14.0f)), "");
      } else {
        std::string label = std::format("{}%", update_state.progress);
        if (update_state.operation == UpdateTaskState::downloading &&
            update_state.total_bytes_total > 0) {
          label = std::format("{}% ({} / {})", update_state.progress,
                              FormatBytes(update_state.total_bytes_downloaded),
                              FormatBytes(update_state.total_bytes_total));
        }
        ProgressBar(static_cast<float>(update_state.progress) / 100.0f,
                    ImVec2(-FLT_MIN, 0.0f), label.c_str());
      }
      PopStyleColor();
      Spacing();
    }

    std::string status = update_state.message;
    const std::size_t update_count = update_state.updates.size();
    const std::string update_count_text =
        std::format("{} update{}", update_count, update_count == 1 ? "" : "s");
    switch (update_state.operation) {
    case UpdateTaskState::ready:
      status = std::format("{} available to install", update_count_text);
      break;
    case UpdateTaskState::downloading:
      if (update_state.message.empty() ||
          update_state.message == "Downloading updates...") {
        status = std::format("Downloading {}...", update_count_text);
      }
      break;
    case UpdateTaskState::installing:
      if (update_state.message.empty() ||
          update_state.message == "Installing updates...") {
        status = std::format("Installing {}...", update_count_text);
      }
      break;
    default:
      break;
    }
    if (!status.empty()) {
      PushStyleColor(ImGuiCol_Text,
                     update_state.operation == UpdateTaskState::failed
                         ? kColRed
                         : kColTextMuted);
      TextWrapped("%s", status.c_str());
      PopStyleColor();
    }

    Spacing();
    RenderActivitySparklines(activity);

    UpdateRebootFlow(update_state);
    RenderRebootBanner(update_state);

    if (!update_state.updates.empty()) {
      Spacing();
      const float list_height =
          std::max(ScalePx(120.0f), GetContentRegionAvail().y);
      const ImGuiTableFlags list_table_flags =
          ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp |
          ImGuiTableFlags_ScrollY;

      PushStyleColor(ImGuiCol_ChildBg, kColInsetBg);
      if (BeginChild("AvailableUpdates", ImVec2(-FLT_MIN, list_height),
                     ImGuiChildFlags_Borders)) {
        if (BeginTable("UpdateProgress", 2, list_table_flags)) {
          TableSetupScrollFreeze(0, 1);
          const float status_col_width = std::max(
              ScalePx(210.0f),
              CalcTextSize("Installed (Restart)").x + style.CellPadding.x * 2.0f +
                  ScalePx(8.0f));
          TableSetupColumn("Update", ImGuiTableColumnFlags_WidthStretch, 1.0f);
          TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed,
                           status_col_width);
          TableHeadersRow();

          for (std::size_t index = 0; index < update_state.updates.size();
               ++index) {
            const UpdateItemProgress item =
                index < update_state.item_progress.size()
                    ? update_state.item_progress[index]
                    : UpdateItemProgress{};
            TableNextRow();
            TableNextColumn();
            AlignTextToFramePadding();
            TextUnformatted(update_state.updates[index].c_str());
            if (IsItemHovered(ImGuiHoveredFlags_DelayShort))
              SetTooltip("%s", update_state.updates[index].c_str());

            TableNextColumn();
            PushID(static_cast<int>(index));
            switch (item.status) {
            case UpdateItemStatus::initializing: {
              PushStyleColor(ImGuiCol_PlotHistogram, kColBlue);
              ProgressBar(-1.0f * static_cast<float>(GetTime()),
                          ImVec2(-FLT_MIN, 0.0f), "Initializing...");
              PopStyleColor();
              break;
            }
            case UpdateItemStatus::verifying: {
              PushStyleColor(ImGuiCol_PlotHistogram, kColBlue);
              ProgressBar(-1.0f * static_cast<float>(GetTime()),
                          ImVec2(-FLT_MIN, 0.0f), "Verifying...");
              PopStyleColor();
              break;
            }
            case UpdateItemStatus::downloading: {
              const bool indeterminate =
                  item.percent == 0 && item.bytes_total == 0;
              const std::string label =
                  indeterminate
                      ? "Downloading..."
                      : (item.bytes_total > 0
                             ? std::format("{}% ({})", item.percent,
                                           FormatBytes(item.bytes_total))
                             : std::format("{}%", item.percent));
              const float fraction =
                  indeterminate ? -1.0f * static_cast<float>(GetTime())
                                : static_cast<float>(item.percent) / 100.0f;
              PushStyleColor(ImGuiCol_PlotHistogram, kColBlue);
              ProgressBar(fraction, ImVec2(-FLT_MIN, 0.0f), label.c_str());
              PopStyleColor();
              break;
            }
            case UpdateItemStatus::installing: {
              const bool indeterminate = item.percent == 0;
              const std::string label =
                  indeterminate ? "Installing..."
                                : std::format("Installing {}%", item.percent);
              const float fraction =
                  indeterminate ? -1.0f * static_cast<float>(GetTime())
                                : static_cast<float>(item.percent) / 100.0f;
              PushStyleColor(ImGuiCol_PlotHistogram, kColBlue);
              ProgressBar(fraction, ImVec2(-FLT_MIN, 0.0f), label.c_str());
              PopStyleColor();
              break;
            }
            case UpdateItemStatus::downloaded:
              AlignTextToFramePadding();
              TextColored(kColGreen, "Downloaded");
              break;
            case UpdateItemStatus::installed:
              AlignTextToFramePadding();
              TextColored(kColGreen, "Installed");
              break;
            case UpdateItemStatus::reboot_required:
              AlignTextToFramePadding();
              TextColored(kColAmber, "Installed (Restart)");
              break;
            case UpdateItemStatus::failed:
              AlignTextToFramePadding();
              TextColored(kColRed, "Failed");
              break;
            case UpdateItemStatus::queued:
              AlignTextToFramePadding();
              PushStyleColor(ImGuiCol_Text, kColTextMuted);
              TextUnformatted("Queued");
              PopStyleColor();
              break;
            case UpdateItemStatus::pending:
            default:
              AlignTextToFramePadding();
              PushStyleColor(ImGuiCol_Text, kColTextMuted);
              TextUnformatted("Pending");
              PopStyleColor();
              break;
            }
            PopID();
          }
          EndTable();
        }
      }
      EndChild();
      PopStyleColor();
    }

    SetNextWindowSize(ImVec2(ScalePx(600.0f), ScalePx(450.0f)),
                      ImGuiCond_FirstUseEver);
    if (BeginPopupModal("Accepted Update EULAs", nullptr,
                        ImGuiWindowFlags_NoSavedSettings)) {
      if (BeginChild("AcceptedEulaText",
                     ImVec2(0, -GetFrameHeightWithSpacing()),
                     ImGuiChildFlags_Borders)) {
        for (std::size_t index = 0; index < update_state.accepted_eulas.size();
             ++index) {
          const auto &eula = update_state.accepted_eulas[index];
          TextUnformatted(eula.title.c_str());
          PushStyleColor(ImGuiCol_Text, kColTextMuted);
          TextWrapped("%s", eula.text.c_str());
          PopStyleColor();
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
  EndChild();
}

} // namespace

void ApplyUITheme() {
  ImGuiStyle &style = GetStyle();
  style.WindowPadding = ImVec2(18.0f, 16.0f);
  style.FramePadding = ImVec2(12.0f, 6.0f);
  style.CellPadding = ImVec2(10.0f, 6.0f);
  style.ItemSpacing = ImVec2(10.0f, 8.0f);
  style.ItemInnerSpacing = ImVec2(6.0f, 6.0f);

  style.WindowBorderSize = 0.0f;
  style.ChildBorderSize = 1.0f;
  style.PopupBorderSize = 1.0f;
  style.FrameBorderSize = 0.0f;

  style.WindowRounding = 0.0f;
  style.ChildRounding = 8.0f;
  style.FrameRounding = 5.0f;
  style.PopupRounding = 6.0f;
  style.ScrollbarRounding = 6.0f;
  style.GrabRounding = 4.0f;

  style.ScaleAllSizes(g_UiScale);

  ImVec4 *colors = style.Colors;
  colors[ImGuiCol_WindowBg] = kColWindowBg;
  colors[ImGuiCol_ChildBg] = kColCardBg;
  colors[ImGuiCol_PopupBg] = kColCardBg;
  colors[ImGuiCol_Border] = kColBorder;
  colors[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);

  colors[ImGuiCol_Text] = kColText;
  colors[ImGuiCol_TextDisabled] = kColTextMuted;

  colors[ImGuiCol_FrameBg] = ImVec4(0.153f, 0.169f, 0.212f, 1.0f);
  colors[ImGuiCol_FrameBgHovered] = ImVec4(0.188f, 0.208f, 0.259f, 1.0f);
  colors[ImGuiCol_FrameBgActive] = ImVec4(0.220f, 0.243f, 0.302f, 1.0f);

  colors[ImGuiCol_Button] = ImVec4(0.165f, 0.188f, 0.239f, 1.0f);
  colors[ImGuiCol_ButtonHovered] = ImVec4(0.216f, 0.243f, 0.306f, 1.0f);
  colors[ImGuiCol_ButtonActive] = ImVec4(0.137f, 0.157f, 0.200f, 1.0f);

  colors[ImGuiCol_Header] = ImVec4(0.184f, 0.208f, 0.263f, 1.0f);
  colors[ImGuiCol_HeaderHovered] = ImVec4(0.227f, 0.255f, 0.322f, 1.0f);
  colors[ImGuiCol_HeaderActive] = ImVec4(0.259f, 0.290f, 0.365f, 1.0f);

  colors[ImGuiCol_TableHeaderBg] = ImVec4(0.125f, 0.137f, 0.173f, 1.0f);
  colors[ImGuiCol_TableBorderStrong] = kColBorder;
  colors[ImGuiCol_TableBorderLight] = WithAlpha(kColBorder, 0.6f);
  colors[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
  colors[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.024f);

  colors[ImGuiCol_Separator] = kColBorder;
  colors[ImGuiCol_ScrollbarBg] = kColInsetBg;
  colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.247f, 0.275f, 0.345f, 1.0f);
  colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.314f, 0.349f, 0.435f, 1.0f);
  colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.380f, 0.420f, 0.518f, 1.0f);
  colors[ImGuiCol_PlotHistogram] = kColBlue;
}

void StartAutomaticTasks(const StartupOptions &options) {
  g_startup_options = options;
  fake_mode = options.fake_mode;
  ResetRebootFlow();
  g_cleanup_done = false;
  g_should_quit = false;

  application_log.append(std::format(
      "[Startup] Options: auto_install={}, auto_reboot={}, auto_resume={}, "
      "reboot={}/{}, auto_activate={}, fake={}.\n",
      options.auto_update_download_install, options.auto_reboot,
      options.auto_resume, options.reboot_count, options.max_reboots,
      options.auto_activate_windows, options.fake_mode));

  update_manager.set_fake_mode(fake_mode, options.auto_resume);
  activation_manager.set_fake_mode(fake_mode);
  activation_manager.check_status(options.auto_activate_windows);
  if (options.auto_reboot && options.auto_logon_user.empty()) {
    application_log.append(std::format(
        "[Startup] Auto-resume target account: {}.\n",
        DetectCurrentAccountDisplayName()));
  }
  if (options.auto_resume) {
    application_log.append(std::format(
        "[Startup] Resumed after reboot (reboot {}/{}).\n",
        options.reboot_count, options.max_reboots));
  }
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
  } else {
    application_log.append("[Startup] Checking for updates.\n");
  }
  update_manager.check_for_updates(options.auto_update_download_install);
}

void RenderUI() {
  const ImGuiViewport *viewport = GetMainViewport();
  SetNextWindowPos(viewport->WorkPos);
  SetNextWindowSize(viewport->WorkSize);
  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
                                 ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoSavedSettings;

  Begin("Driver & Windows Updater", nullptr, flags);

  const UpdateSnapshot update_state = update_manager.snapshot();
  activity_monitor.set_fake_mode(fake_mode, update_state.operation);
  const ActivitySnapshot activity = activity_monitor.snapshot();
  RenderHeader(update_state);
  Spacing();

  RenderHardwareSpecs(fake_mode);
  Spacing();

  RenderWindowsAndDriverUpdates(update_state, activity);

  End();
}

void CleanupUI() {}

bool ShouldQuitApplication() { return g_should_quit; }

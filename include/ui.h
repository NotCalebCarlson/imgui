#pragma once
#include <string>

#include "imgui.h"

constexpr float kDefaultUiScale = 0.85f;

extern ImFont *g_FontRegular;
extern ImFont *g_FontLarge;
extern float g_UiScale;

struct StartupOptions {
  bool auto_update_download_install = false;
  bool auto_reboot = false;
  bool auto_resume = false;
  bool auto_exit = false;
  bool auto_activate_windows = false;
  bool fake_mode = false;
  bool show_console = false;
  bool show_demo = false;
  int reboot_count = 0;
  int max_reboots = 5;
  float ui_scale = kDefaultUiScale;
  std::wstring auto_logon_user; // Empty = auto-detect current user.
  std::wstring auto_logon_password;
  bool has_auto_logon_password = false;
};

void ApplyUITheme();
void StartAutomaticTasks(const StartupOptions &options);
void RenderUI();
void CleanupUI();
bool ShouldQuitApplication();

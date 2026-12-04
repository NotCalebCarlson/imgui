#pragma once
#include <string>

#include "imgui.h"

extern ImFont *g_FontRegular;
extern ImFont *g_FontLarge;

struct StartupOptions {
  bool auto_update_download_install = false;
  bool auto_reboot = false;
  bool auto_resume = false;
  bool auto_exit = false;
  bool fake_mode = false;
  bool show_console = false;
  bool show_demo = false;
  int reboot_count = 0;
  int max_reboots = 5;
  std::wstring auto_logon_user = L"Administrator";
};

void ApplyUITheme();
void StartAutomaticTasks(const StartupOptions &options);
void RenderUI();
void CleanupUI();
bool ShouldQuitApplication();

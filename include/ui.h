#pragma once
#include "imgui.h"

extern ImFont *g_FontRegular;
extern ImFont *g_FontLarge;

struct StartupOptions {
  bool auto_update_download_install = false;
};

void StartAutomaticTasks(const StartupOptions &options);
void RenderUI();
void CleanupUI();

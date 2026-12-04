#pragma once

#include <string>

struct AutoResumeConfig {
  std::wstring username; // Empty = auto-detect current interactive user.
  std::wstring password;
  bool preserve_existing_password = false;
  int next_reboot_count = 1;
  int max_reboots = 5;
  bool auto_exit = false;
  bool auto_activate = false;
  bool fake_mode = false;
};

/// Returns the current process user account as "DOMAIN\\User" (UTF-8).
std::string DetectCurrentAccountDisplayName();

/// Returns true while MDT's staging directory (C:\MININT) is still present.
bool IsMdtCleanupInProgress();

/// Enables Windows AutoAdminLogon under HKLM\...\Winlogon for the target user.
/// Non-empty passwords are stored in the LSA private data store (DefaultPassword).
bool ConfigureAutoAdminLogon(const std::wstring &username,
                             const std::wstring &password,
                             bool preserve_existing_password,
                             std::string &error);

/// Disables AutoAdminLogon and removes stored password/count values.
bool ClearAutoAdminLogon(std::string &error);

/// Registers an elevated ONLOGON Scheduled Task to resume app.exe after reboot.
bool RegisterResumeScheduledTask(const AutoResumeConfig &config,
                                 std::string &error);

/// Deletes the auto-resume Scheduled Task if it exists.
bool DeleteResumeScheduledTask(std::string &error);

/// Enables SE_SHUTDOWN_NAME and initiates an immediate system restart.
bool TriggerSystemReboot(std::string &error);

/// Registers the resume task, enables AutoAdminLogon, and reboots (or logs in fake mode).
bool PrepareAndTriggerAutoReboot(const AutoResumeConfig &config,
                                 std::string &error);

/// Removes any auto-resume Scheduled Task and clears AutoAdminLogon.
void CleanupAutoResume(bool fake_mode);

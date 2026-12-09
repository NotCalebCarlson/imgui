#include "auto_resume.h"

#include <windows.h>
#include <ntsecapi.h>
#include <sddl.h>

#include <cwchar>
#include <format>
#include <string>
#include <vector>

#include "log.h"

namespace {

constexpr wchar_t kWinlogonSubkey[] =
    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";
constexpr wchar_t kTaskName[] = L"DriverInstallerAutoResume";
constexpr wchar_t kMdtStagingDir[] = L"C:\\MININT";
constexpr wchar_t kLsaDefaultPasswordKey[] = L"DefaultPassword";

std::string WideToUtf8(const std::wstring &text) {
  if (text.empty())
    return {};
  const int required = WideCharToMultiByte(
      CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
      nullptr, nullptr);
  if (required <= 0)
    return {};
  std::string result(static_cast<std::size_t>(required), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      result.data(), required, nullptr, nullptr);
  return result;
}

std::string FormatWin32Error(const char *action, DWORD error_code) {
  return std::format("{} failed (Windows error {}).", action, error_code);
}

LSA_UNICODE_STRING MakeLsaUnicodeString(const wchar_t *text,
                                        std::size_t char_len) {
  LSA_UNICODE_STRING str{};
  str.Buffer = const_cast<PWSTR>(text);
  str.Length = static_cast<USHORT>(char_len * sizeof(wchar_t));
  str.MaximumLength =
      static_cast<USHORT>((char_len + 1) * sizeof(wchar_t));
  return str;
}

bool StoreLsaDefaultPassword(const std::wstring &password, std::string &error) {
  LSA_OBJECT_ATTRIBUTES attrs{};
  LSA_HANDLE policy = nullptr;
  NTSTATUS status = LsaOpenPolicy(nullptr, &attrs, POLICY_CREATE_SECRET, &policy);
  if (status != 0) {
    error = FormatWin32Error("Opening LSA policy",
                             LsaNtStatusToWinError(status));
    return false;
  }

  LSA_UNICODE_STRING key =
      MakeLsaUnicodeString(kLsaDefaultPasswordKey,
                           std::wcslen(kLsaDefaultPasswordKey));
  LSA_UNICODE_STRING secret =
      MakeLsaUnicodeString(password.c_str(), password.size());
  status = LsaStorePrivateData(policy, &key, &secret);
  LsaClose(policy);

  if (status != 0) {
    error = FormatWin32Error("Storing LSA DefaultPassword secret",
                             LsaNtStatusToWinError(status));
    return false;
  }
  return true;
}

bool DeleteLsaDefaultPassword(std::string &error) {
  LSA_OBJECT_ATTRIBUTES attrs{};
  LSA_HANDLE policy = nullptr;
  NTSTATUS status = LsaOpenPolicy(nullptr, &attrs, POLICY_CREATE_SECRET, &policy);
  if (status != 0) {
    error = FormatWin32Error("Opening LSA policy",
                             LsaNtStatusToWinError(status));
    return false;
  }

  LSA_UNICODE_STRING key =
      MakeLsaUnicodeString(kLsaDefaultPasswordKey,
                           std::wcslen(kLsaDefaultPasswordKey));
  status = LsaStorePrivateData(policy, &key, nullptr);
  LsaClose(policy);

  if (status != 0) {
    const DWORD win_err = LsaNtStatusToWinError(status);
    if (win_err != ERROR_FILE_NOT_FOUND) {
      error = FormatWin32Error("Removing LSA DefaultPassword secret", win_err);
      return false;
    }
  }
  return true;
}

std::wstring XmlEscape(const std::wstring &value) {
  std::wstring escaped;
  escaped.reserve(value.size());
  for (wchar_t ch : value) {
    switch (ch) {
    case L'&':
      escaped += L"&amp;";
      break;
    case L'<':
      escaped += L"&lt;";
      break;
    case L'>':
      escaped += L"&gt;";
      break;
    case L'"':
      escaped += L"&quot;";
      break;
    case L'\'':
      escaped += L"&apos;";
      break;
    default:
      escaped.push_back(ch);
      break;
    }
  }
  return escaped;
}

std::wstring QuoteCommandLineArg(const std::wstring &arg) {
  if (arg.empty())
    return L"\"\"";
  if (arg.find_first_of(L" \t\"") == std::wstring::npos)
    return arg;

  std::wstring quoted = L"\"";
  size_t backslashes = 0;
  for (wchar_t ch : arg) {
    if (ch == L'\\') {
      ++backslashes;
    } else if (ch == L'"') {
      quoted.append(backslashes * 2 + 1, L'\\');
      quoted.push_back(L'"');
      backslashes = 0;
    } else {
      quoted.append(backslashes, L'\\');
      backslashes = 0;
      quoted.push_back(ch);
    }
  }
  quoted.append(backslashes * 2, L'\\');
  quoted.push_back(L'"');
  return quoted;
}

bool SetRegistryString(HKEY key, const wchar_t *name, const std::wstring &value,
                       std::string &error) {
  const DWORD byte_size = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
  const LSTATUS status = RegSetValueExW(
      key, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()),
      byte_size);
  if (status != ERROR_SUCCESS) {
    error = FormatWin32Error("Writing Winlogon registry value",
                             static_cast<DWORD>(status));
    return false;
  }
  return true;
}

void DeleteRegistryValueIfPresent(HKEY key, const wchar_t *name) {
  const LSTATUS status = RegDeleteValueW(key, name);
  if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) {
    application_log.append(
        std::format("[AutoResume] [Warning] Could not remove registry value "
                    "(error {}).\n",
                    status));
  }
}

void ResolveCurrentAccount(std::wstring &domain, std::wstring &username) {
  domain.clear();
  username.clear();

  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    DWORD token_info_size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &token_info_size);
    if (token_info_size > 0) {
      std::vector<BYTE> buffer(token_info_size);
      if (GetTokenInformation(token, TokenUser, buffer.data(), token_info_size,
                              &token_info_size)) {
        const auto *user = reinterpret_cast<const TOKEN_USER *>(buffer.data());
        DWORD name_len = 0;
        DWORD domain_len = 0;
        SID_NAME_USE sid_use = SidTypeUnknown;
        LookupAccountSidW(nullptr, user->User.Sid, nullptr, &name_len, nullptr,
                          &domain_len, &sid_use);
        if (name_len > 0) {
          std::vector<wchar_t> name_buf(name_len);
          std::vector<wchar_t> domain_buf(domain_len > 0 ? domain_len : 1);
          if (LookupAccountSidW(nullptr, user->User.Sid, name_buf.data(),
                                &name_len, domain_buf.data(), &domain_len,
                                &sid_use)) {
            username.assign(name_buf.data());
            domain.assign(domain_buf.data());
          }
        }
      }
    }
    CloseHandle(token);
  }

  if (username.empty()) {
    DWORD len = 0;
    GetUserNameW(nullptr, &len);
    if (len > 0) {
      std::vector<wchar_t> buf(len);
      if (GetUserNameW(buf.data(), &len))
        username.assign(buf.data());
    }
  }
  if (username.empty())
    username = L"Administrator";

  if (domain.empty()) {
    wchar_t computer_name[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD computer_len = MAX_COMPUTERNAME_LENGTH + 1;
    domain = GetComputerNameW(computer_name, &computer_len) ? computer_name
                                                            : L".";
  }
}

void ResolveTargetAccount(const std::wstring &configured_username,
                          std::wstring &domain, std::wstring &username) {
  if (configured_username.empty()) {
    ResolveCurrentAccount(domain, username);
    return;
  }

  const size_t slash = configured_username.find(L'\\');
  if (slash != std::wstring::npos && slash > 0 &&
      slash + 1 < configured_username.size()) {
    domain = configured_username.substr(0, slash);
    username = configured_username.substr(slash + 1);
    return;
  }

  wchar_t computer_name[MAX_COMPUTERNAME_LENGTH + 1]{};
  DWORD computer_len = MAX_COMPUTERNAME_LENGTH + 1;
  domain =
      GetComputerNameW(computer_name, &computer_len) ? computer_name : L".";
  username = configured_username;
}

std::wstring ResolveTargetUserSid(const std::wstring &username) {
  if (!username.empty()) {
    DWORD sid_size = 0;
    DWORD domain_size = 0;
    SID_NAME_USE sid_type = SidTypeUnknown;
    LookupAccountNameW(nullptr, username.c_str(), nullptr, &sid_size, nullptr,
                       &domain_size, &sid_type);
    if (sid_size > 0) {
      std::vector<BYTE> sid_buffer(sid_size);
      std::vector<wchar_t> domain_buffer(domain_size > 0 ? domain_size : 1);
      if (LookupAccountNameW(nullptr, username.c_str(), sid_buffer.data(),
                             &sid_size, domain_buffer.data(), &domain_size,
                             &sid_type)) {
        LPWSTR sid_string = nullptr;
        if (ConvertSidToStringSidW(sid_buffer.data(), &sid_string)) {
          std::wstring result(sid_string);
          LocalFree(sid_string);
          return result;
        }
      }
    }
  }

  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    return {};

  DWORD token_info_size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &token_info_size);
  std::wstring result;
  if (token_info_size > 0) {
    std::vector<BYTE> buffer(token_info_size);
    if (GetTokenInformation(token, TokenUser, buffer.data(), token_info_size,
                            &token_info_size)) {
      const auto *user = reinterpret_cast<const TOKEN_USER *>(buffer.data());
      LPWSTR sid_string = nullptr;
      if (ConvertSidToStringSidW(user->User.Sid, &sid_string)) {
        result = sid_string;
        LocalFree(sid_string);
      }
    }
  }
  CloseHandle(token);
  return result;
}

bool RunSchtasks(const std::wstring &arguments, DWORD &exit_code,
                 std::string &output, std::string &error) {
  wchar_t system_dir[MAX_PATH]{};
  const UINT len = GetSystemDirectoryW(system_dir, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) {
    error = "Could not locate the Windows System32 directory.";
    return false;
  }

  const std::wstring exe_path = std::wstring(system_dir) + L"\\schtasks.exe";
  std::wstring command_line =
      QuoteCommandLineArg(exe_path) + L" " + arguments;

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
    error = FormatWin32Error("Creating process output pipe", GetLastError());
    return false;
  }
  SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = write_pipe;
  si.hStdError = write_pipe;

  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> cmd_buf(command_line.begin(), command_line.end());
  cmd_buf.push_back(L'\0');

  const BOOL created = CreateProcessW(
      exe_path.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE,
      CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
  CloseHandle(write_pipe);

  if (!created) {
    CloseHandle(read_pipe);
    error = FormatWin32Error("Starting schtasks.exe", GetLastError());
    return false;
  }

  output.clear();
  char buffer[512];
  DWORD bytes_read = 0;
  while (ReadFile(read_pipe, buffer, sizeof(buffer), &bytes_read, nullptr) &&
         bytes_read > 0) {
    output.append(buffer, bytes_read);
  }
  CloseHandle(read_pipe);

  WaitForSingleObject(pi.hProcess, 30000);
  if (!GetExitCodeProcess(pi.hProcess, &exit_code)) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    error = FormatWin32Error("Reading schtasks.exe exit code", GetLastError());
    return false;
  }

  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

std::wstring BuildTaskXml(const std::wstring &exe_path,
                          const AutoResumeConfig &config,
                          const std::wstring &user_sid) {
  std::wstring args = L"--auto-update-download-install --auto-reboot --auto-resume";
  args += L" --reboot-count " + std::to_wstring(config.next_reboot_count);
  args += L" --max-reboots " + std::to_wstring(config.max_reboots);
  if (config.auto_exit)
    args += L" --auto-exit";
  if (config.auto_activate)
    args += L" --auto-activate";
  if (!config.username.empty())
    args += L" --auto-logon-user " + QuoteCommandLineArg(config.username);

  std::wstring fallback_domain;
  std::wstring fallback_user;
  if (user_sid.empty())
    ResolveTargetAccount(config.username, fallback_domain, fallback_user);

  const std::wstring user_id_element =
      user_sid.empty()
          ? (L"<UserId>" + XmlEscape(fallback_user) + L"</UserId>")
          : (L"<UserId>" + XmlEscape(user_sid) + L"</UserId>");

  return L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
         L"<Task version=\"1.3\" "
         L"xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
         L"  <RegistrationInfo>\r\n"
         L"    <Description>Resumes Driver Installer after an automatic update "
         L"reboot.</Description>\r\n"
         L"  </RegistrationInfo>\r\n"
         L"  <Triggers>\r\n"
         L"    <LogonTrigger>\r\n"
         L"      <Enabled>true</Enabled>\r\n"
         L"      <Delay>PT5S</Delay>\r\n"
         L"      " +
         user_id_element +
         L"\r\n"
         L"    </LogonTrigger>\r\n"
         L"  </Triggers>\r\n"
         L"  <Principals>\r\n"
         L"    <Principal id=\"Author\">\r\n"
         L"      " +
         user_id_element +
         L"\r\n"
         L"      <LogonType>InteractiveToken</LogonType>\r\n"
         L"      <RunLevel>HighestAvailable</RunLevel>\r\n"
         L"    </Principal>\r\n"
         L"  </Principals>\r\n"
         L"  <Settings>\r\n"
         L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
         L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
         L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
         L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
         L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
         L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
         L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
         L"    <Enabled>true</Enabled>\r\n"
         L"    <Hidden>false</Hidden>\r\n"
         L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
         L"    <Priority>7</Priority>\r\n"
         L"  </Settings>\r\n"
         L"  <Actions Context=\"Author\">\r\n"
         L"    <Exec>\r\n"
         L"      <Command>" +
         XmlEscape(exe_path) +
         L"</Command>\r\n"
         L"      <Arguments>" +
         XmlEscape(args) +
         L"</Arguments>\r\n"
         L"    </Exec>\r\n"
         L"  </Actions>\r\n"
         L"</Task>\r\n";
}

bool WriteUtf16XmlFile(const std::wstring &path, const std::wstring &content,
                       std::string &error) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    error = FormatWin32Error("Creating temporary Scheduled Task XML",
                             GetLastError());
    return false;
  }

  const wchar_t bom = 0xFEFF;
  DWORD written = 0;
  const BOOL bom_ok = WriteFile(file, &bom, sizeof(bom), &written, nullptr);
  const DWORD byte_count =
      static_cast<DWORD>(content.size() * sizeof(wchar_t));
  const BOOL body_ok =
      bom_ok && WriteFile(file, content.data(), byte_count, &written, nullptr);
  const DWORD write_err = GetLastError();
  CloseHandle(file);

  if (!body_ok) {
    DeleteFileW(path.c_str());
    error = FormatWin32Error("Writing temporary Scheduled Task XML", write_err);
    return false;
  }
  return true;
}

} // namespace

std::string DetectCurrentAccountDisplayName() {
  std::wstring domain;
  std::wstring username;
  ResolveCurrentAccount(domain, username);
  return WideToUtf8(domain + L"\\" + username);
}

bool IsMdtCleanupInProgress() {
  const DWORD attrs = GetFileAttributesW(kMdtStagingDir);
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool ConfigureAutoAdminLogon(const std::wstring &username,
                             const std::wstring &password,
                             bool preserve_existing_password,
                             std::string &error) {
  HKEY key = nullptr;
  const LSTATUS open_status = RegCreateKeyExW(
      HKEY_LOCAL_MACHINE, kWinlogonSubkey, 0, nullptr, REG_OPTION_NON_VOLATILE,
      KEY_SET_VALUE | KEY_QUERY_VALUE | KEY_WOW64_64KEY, nullptr, &key,
      nullptr);
  if (open_status != ERROR_SUCCESS) {
    error = FormatWin32Error("Opening Winlogon registry key",
                             static_cast<DWORD>(open_status));
    return false;
  }

  std::wstring domain;
  std::wstring target_user;
  ResolveTargetAccount(username, domain, target_user);

  bool ok =
      SetRegistryString(key, L"AutoAdminLogon", L"1", error) &&
      SetRegistryString(key, L"DefaultUserName", target_user, error) &&
      SetRegistryString(key, L"DefaultDomainName", domain, error);

  if (ok && !preserve_existing_password) {
    if (!password.empty()) {
      // Store non-empty passwords in LSA private data rather than plaintext registry.
      DeleteRegistryValueIfPresent(key, L"DefaultPassword");
      ok = StoreLsaDefaultPassword(password, error);
    } else {
      std::string lsa_err;
      if (!DeleteLsaDefaultPassword(lsa_err)) {
        application_log.append(
            std::format("[AutoResume] [Warning] {}\n", lsa_err));
      }
      ok = SetRegistryString(key, L"DefaultPassword", L"", error);
    }
  }

  if (ok) {
    // Clear any leftover AutoLogonCount (e.g. from MDT) so Windows does not
    // immediately disable AutoAdminLogon before multi-reboot updates finish.
    DeleteRegistryValueIfPresent(key, L"AutoLogonCount");
  }

  RegCloseKey(key);
  if (ok) {
    const char *cred_note =
        preserve_existing_password
            ? "preserving existing stored credentials"
            : (password.empty() ? "blank password" : "LSA secret");
    application_log.append(std::format(
        "[AutoResume] Configured AutoAdminLogon for '{}\\{}' ({}).\n",
        WideToUtf8(domain), WideToUtf8(target_user), cred_note));
  }
  return ok;
}

bool ClearAutoAdminLogon(std::string &error) {
  std::string lsa_err;
  const bool lsa_ok = DeleteLsaDefaultPassword(lsa_err);

  HKEY key = nullptr;
  const LSTATUS open_status =
      RegOpenKeyExW(HKEY_LOCAL_MACHINE, kWinlogonSubkey, 0,
                    KEY_SET_VALUE | KEY_WOW64_64KEY, &key);
  if (open_status == ERROR_FILE_NOT_FOUND) {
    if (!lsa_ok) {
      error = lsa_err;
      return false;
    }
    return true;
  }
  if (open_status != ERROR_SUCCESS) {
    error = FormatWin32Error("Opening Winlogon registry key",
                             static_cast<DWORD>(open_status));
    return false;
  }

  const bool reg_ok = SetRegistryString(key, L"AutoAdminLogon", L"0", error);
  DeleteRegistryValueIfPresent(key, L"DefaultPassword");
  DeleteRegistryValueIfPresent(key, L"AutoLogonCount");
  RegCloseKey(key);

  if (!reg_ok)
    return false;
  if (!lsa_ok) {
    error = lsa_err;
    return false;
  }

  application_log.append(
      "[AutoResume] Disabled AutoAdminLogon and removed stored credentials.\n");
  return true;
}

bool RegisterResumeScheduledTask(const AutoResumeConfig &config,
                                 std::string &error) {
  std::vector<wchar_t> exe_buf(MAX_PATH);
  DWORD exe_len = 0;
  while (true) {
    exe_len = GetModuleFileNameW(nullptr, exe_buf.data(),
                                 static_cast<DWORD>(exe_buf.size()));
    if (exe_len == 0) {
      error = FormatWin32Error("Determining executable path", GetLastError());
      return false;
    }
    if (exe_len < exe_buf.size() - 1)
      break;
    exe_buf.resize(exe_buf.size() * 2);
  }
  const std::wstring exe_path(exe_buf.data(), exe_len);

  wchar_t temp_dir[MAX_PATH]{};
  const DWORD temp_len = GetTempPathW(MAX_PATH, temp_dir);
  if (temp_len == 0 || temp_len >= MAX_PATH) {
    error = FormatWin32Error("Locating temporary directory", GetLastError());
    return false;
  }
  const std::wstring xml_path =
      std::wstring(temp_dir) + L"DriverInstallerAutoResume.xml";

  const std::wstring sid = ResolveTargetUserSid(config.username);
  const std::wstring xml = BuildTaskXml(exe_path, config, sid);
  if (!WriteUtf16XmlFile(xml_path, xml, error))
    return false;

  const std::wstring args = std::wstring(L"/Create /TN ") +
                            QuoteCommandLineArg(kTaskName) + L" /XML " +
                            QuoteCommandLineArg(xml_path) + L" /F";
  DWORD exit_code = 0;
  std::string output;
  const bool ran = RunSchtasks(args, exit_code, output, error);
  DeleteFileW(xml_path.c_str());

  if (!ran)
    return false;
  if (exit_code != 0) {
    error = std::format("schtasks /Create failed (exit code {}): {}",
                        exit_code, output);
    return false;
  }

  application_log.append(std::format(
      "[AutoResume] Registered elevated ONLOGON Scheduled Task '{}'.\n",
      WideToUtf8(kTaskName)));
  return true;
}

bool DeleteResumeScheduledTask(std::string &error) {
  const std::wstring query_args =
      std::wstring(L"/Query /TN ") + QuoteCommandLineArg(kTaskName);
  DWORD exit_code = 0;
  std::string output;
  if (!RunSchtasks(query_args, exit_code, output, error))
    return false;
  if (exit_code != 0) {
    // Task is not registered; nothing to delete.
    return true;
  }

  const std::wstring delete_args =
      std::wstring(L"/Delete /TN ") + QuoteCommandLineArg(kTaskName) + L" /F";
  if (!RunSchtasks(delete_args, exit_code, output, error))
    return false;
  if (exit_code != 0) {
    error = std::format("schtasks /Delete failed (exit code {}): {}",
                        exit_code, output);
    return false;
  }

  application_log.append(std::format(
      "[AutoResume] Deleted Scheduled Task '{}'.\n", WideToUtf8(kTaskName)));
  return true;
}

bool TriggerSystemReboot(std::string &error) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
    error = FormatWin32Error("Opening process token", GetLastError());
    return false;
  }

  TOKEN_PRIVILEGES tp{};
  if (!LookupPrivilegeValueW(nullptr, L"SeShutdownPrivilege",
                             &tp.Privileges[0].Luid)) {
    const DWORD lookup_err = GetLastError();
    CloseHandle(token);
    error = FormatWin32Error("Looking up shutdown privilege", lookup_err);
    return false;
  }

  tp.PrivilegeCount = 1;
  tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
  const DWORD adjust_err = GetLastError();
  CloseHandle(token);
  if (adjust_err != ERROR_SUCCESS) {
    error = FormatWin32Error("Enabling SE_SHUTDOWN_NAME privilege", adjust_err);
    return false;
  }

  wchar_t message[] =
      L"Restarting to complete Windows and driver updates.";
  const BOOL initiated = InitiateSystemShutdownExW(
      nullptr, message, 0, TRUE, TRUE,
      SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_INSTALLATION |
          SHTDN_REASON_FLAG_PLANNED);
  if (!initiated) {
    error = FormatWin32Error("Initiating system reboot", GetLastError());
    return false;
  }

  application_log.append("[AutoResume] System reboot initiated.\n");
  return true;
}

bool PrepareAndTriggerAutoReboot(const AutoResumeConfig &config,
                                 std::string &error) {
  if (config.fake_mode) {
    std::wstring domain;
    std::wstring target_user;
    ResolveTargetAccount(config.username, domain, target_user);
    application_log.append(std::format(
        "[AutoResume] [Fake mode] Would register ONLOGON Scheduled Task '{}' "
        "(reboot {}/{}), configure AutoAdminLogon for '{}\\{}', and reboot.\n",
        WideToUtf8(kTaskName), config.next_reboot_count, config.max_reboots,
        WideToUtf8(domain), WideToUtf8(target_user)));
    return true;
  }

  if (!RegisterResumeScheduledTask(config, error))
    return false;

  if (!ConfigureAutoAdminLogon(config.username, config.password,
                               config.preserve_existing_password, error)) {
    std::string rollback_err;
    DeleteResumeScheduledTask(rollback_err);
    return false;
  }

  if (!TriggerSystemReboot(error)) {
    std::string rollback_err;
    ClearAutoAdminLogon(rollback_err);
    DeleteResumeScheduledTask(rollback_err);
    return false;
  }

  return true;
}

void CleanupAutoResume(bool fake_mode) {
  if (fake_mode) {
    application_log.append(
        "[AutoResume] [Fake mode] Would delete Scheduled Task and disable "
        "AutoAdminLogon.\n");
    return;
  }

  std::string error;
  if (!DeleteResumeScheduledTask(error)) {
    application_log.append(
        std::format("[AutoResume] [Warning] {}\n", error));
  }
  if (!ClearAutoAdminLogon(error)) {
    application_log.append(
        std::format("[AutoResume] [Warning] {}\n", error));
  }
}

#include "activation.h"

#include <windows.h>
#include <comdef.h>
#include <wbemidl.h>

#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "log.h"

namespace {

template <typename T> class ComPtr {
public:
  ComPtr() = default;
  ~ComPtr() { reset(); }

  ComPtr(const ComPtr &) = delete;
  ComPtr &operator=(const ComPtr &) = delete;

  T **put() {
    reset();
    return &value;
  }

  T *get() const { return value; }
  T *operator->() const { return value; }
  explicit operator bool() const { return value != nullptr; }

  void reset() {
    if (value != nullptr) {
      value->Release();
      value = nullptr;
    }
  }

private:
  T *value = nullptr;
};

std::string WideToUtf8(const wchar_t *text, int length = -1) {
  if (text == nullptr)
    return {};
  const int required =
      WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
  if (required <= 0)
    return {};
  std::string result(static_cast<std::size_t>(required), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, length, result.data(), required,
                      nullptr, nullptr);
  if (!result.empty() && result.back() == '\0')
    result.pop_back();
  return result;
}

std::string BstrToUtf8(BSTR value) {
  if (value == nullptr)
    return {};
  const UINT len = SysStringLen(value);
  if (len == 0)
    return {};
  return WideToUtf8(value, static_cast<int>(len));
}

std::string FormatHresult(const char *action, HRESULT hr) {
  return std::format("{} failed (HRESULT 0x{:08X}).", action,
                     static_cast<unsigned long>(hr));
}

std::string LicenseStatusLabel(LONG status) {
  switch (status) {
  case 0:
    return "Unlicensed";
  case 1:
    return "Licensed";
  case 2:
    return "OOB Grace Period";
  case 3:
    return "OOT Grace Period";
  case 4:
    return "Non-Genuine Grace";
  case 5:
    return "Notification";
  case 6:
    return "Extended Grace";
  default:
    return std::format("Status {}", status);
  }
}

std::string SimplifyProductEdition(const std::string &name) {
  // Trim common "Windows(R), " prefix from SoftwareLicensingProduct.Name.
  const std::string prefix = "Windows(R), ";
  if (name.rfind(prefix, 0) == 0)
    return name.substr(prefix.size());
  return name;
}

bool RunSystemTool(const wchar_t *executable_name,
                   const std::wstring &arguments, DWORD &exit_code,
                   std::string &output, std::string &error) {
  wchar_t system_dir[MAX_PATH]{};
  const UINT len = GetSystemDirectoryW(system_dir, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) {
    error = "Could not locate Windows System32 directory.";
    return false;
  }

  const std::wstring exe_path =
      std::wstring(system_dir) + L"\\" + executable_name;
  if (GetFileAttributesW(exe_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    error = std::format("{} was not found in System32.",
                        WideToUtf8(executable_name));
    return false;
  }

  std::wstring command_line = L"\"" + exe_path + L"\" " + arguments;

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
    error = std::format("Creating output pipe failed (error {}).",
                        GetLastError());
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
    error = std::format("Starting {} failed (error {}).",
                        WideToUtf8(executable_name), GetLastError());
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

  WaitForSingleObject(pi.hProcess, 60000);
  if (!GetExitCodeProcess(pi.hProcess, &exit_code)) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    error = std::format("Reading {} exit code failed (error {}).",
                        WideToUtf8(executable_name), GetLastError());
    return false;
  }

  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

bool SystemToolExists(const wchar_t *executable_name) {
  wchar_t system_dir[MAX_PATH]{};
  const UINT len = GetSystemDirectoryW(system_dir, MAX_PATH);
  if (len == 0 || len >= MAX_PATH)
    return false;
  const std::wstring exe_path =
      std::wstring(system_dir) + L"\\" + executable_name;
  return GetFileAttributesW(exe_path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring SystemToolPath(const wchar_t *executable_name) {
  wchar_t system_dir[MAX_PATH]{};
  const UINT len = GetSystemDirectoryW(system_dir, MAX_PATH);
  if (len == 0 || len >= MAX_PATH)
    return executable_name;
  return std::wstring(system_dir) + L"\\" + executable_name;
}

} // namespace

class ActivationManager::Impl {
public:
  Impl() : worker([this] { run(); }) {}

  ~Impl() {
    {
      std::lock_guard lock(mutex);
      stopping = true;
    }
    condition.notify_one();
    worker.join();
  }

  void check_status(bool auto_activate_if_needed) {
    {
      std::lock_guard lock(mutex);
      if (is_busy(snapshot.state))
        return;
      command = auto_activate_if_needed ? Command::check_and_activate
                                        : Command::check;
      snapshot.state = ActivationState::checking;
      snapshot.status_text = "Checking...";
    }
    condition.notify_one();
  }

  void activate() {
    {
      std::lock_guard lock(mutex);
      if (is_busy(snapshot.state))
        return;
      command = Command::activate;
      snapshot.state = ActivationState::activating;
      snapshot.status_text = "Activating...";
    }
    condition.notify_one();
  }

  void set_fake_mode(bool enabled) {
    std::lock_guard lock(mutex);
    fake_mode = enabled;
  }

  ActivationSnapshot snapshot_copy() const {
    std::lock_guard lock(mutex);
    return snapshot;
  }

private:
  enum class Command { none, check, check_and_activate, activate };

  static bool is_busy(ActivationState state) {
    return state == ActivationState::checking ||
           state == ActivationState::activating;
  }

  static void log_event(const std::string &message) {
    application_log.append("[Activation] " + message + "\n");
  }

  void set_snapshot(ActivationState state, std::string status_text,
                    std::string edition = {}) {
    std::lock_guard lock(mutex);
    snapshot.state = state;
    snapshot.status_text = std::move(status_text);
    if (!edition.empty())
      snapshot.edition = std::move(edition);
  }

  bool connect_wmi(ComPtr<IWbemServices> &services, std::string &error) {
    ComPtr<IWbemLocator> locator;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_IWbemLocator,
                                  reinterpret_cast<void **>(locator.put()));
    if (FAILED(hr)) {
      error = FormatHresult("Creating WMI locator", hr);
      return false;
    }

    BSTR ns = SysAllocString(L"ROOT\\CIMV2");
    if (ns == nullptr) {
      error = "Could not allocate WMI namespace string.";
      return false;
    }
    hr = locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr,
                                nullptr, services.put());
    SysFreeString(ns);
    if (FAILED(hr)) {
      error = FormatHresult("Connecting to ROOT\\CIMV2", hr);
      return false;
    }

    hr = CoSetProxyBlanket(services.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE,
                           nullptr, RPC_C_AUTHN_LEVEL_CALL,
                           RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    if (FAILED(hr)) {
      error = FormatHresult("Configuring WMI proxy security", hr);
      return false;
    }
    return true;
  }

  bool query_windows_activation(bool &is_activated, std::string &detail,
                                std::string &edition, std::string &error) {
    is_activated = false;
    detail.clear();
    edition.clear();

    ComPtr<IWbemServices> services;
    if (!connect_wmi(services, error))
      return false;

    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(
        L"SELECT Name, LicenseStatus, PartialProductKey FROM "
        L"SoftwareLicensingProduct WHERE "
        L"ApplicationID='55c92734-d682-4d71-983e-d6ec3f16059f' AND "
        L"PartialProductKey IS NOT NULL");
    if (lang == nullptr || query == nullptr) {
      if (lang != nullptr)
        SysFreeString(lang);
      if (query != nullptr)
        SysFreeString(query);
      error = "Could not allocate WMI query strings.";
      return false;
    }

    ComPtr<IEnumWbemClassObject> enumerator;
    const HRESULT hr = services->ExecQuery(
        lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
        nullptr, enumerator.put());
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr)) {
      error = FormatHresult("Querying SoftwareLicensingProduct", hr);
      return false;
    }

    bool found_any = false;
    LONG fallback_status = -1;
    while (true) {
      IWbemClassObject *raw_obj = nullptr;
      ULONG returned = 0;
      const HRESULT next_hr = enumerator->Next(WBEM_INFINITE, 1, &raw_obj, &returned);
      if (FAILED(next_hr) || returned == 0 || raw_obj == nullptr)
        break;

      ComPtr<IWbemClassObject> obj;
      *obj.put() = raw_obj;
      found_any = true;

      VARIANT name_var;
      VariantInit(&name_var);
      std::string row_edition;
      if (SUCCEEDED(obj->Get(L"Name", 0, &name_var, nullptr, nullptr)) &&
          name_var.vt == VT_BSTR) {
        row_edition = SimplifyProductEdition(BstrToUtf8(name_var.bstrVal));
      }
      VariantClear(&name_var);

      VARIANT status_var;
      VariantInit(&status_var);
      LONG license_status = -1;
      if (SUCCEEDED(
              obj->Get(L"LicenseStatus", 0, &status_var, nullptr, nullptr))) {
        if (status_var.vt == VT_I4)
          license_status = status_var.lVal;
        else if (status_var.vt == VT_UI4)
          license_status = static_cast<LONG>(status_var.ulVal);
      }
      VariantClear(&status_var);

      if (edition.empty() && !row_edition.empty())
        edition = row_edition;
      if (fallback_status < 0)
        fallback_status = license_status;

      if (license_status == 1) {
        is_activated = true;
        if (!row_edition.empty())
          edition = row_edition;
        detail = "Licensed";
        break;
      }
    }

    if (!found_any) {
      detail = "No product key installed";
    } else if (!is_activated) {
      detail = LicenseStatusLabel(fallback_status);
    }
    return true;
  }

  std::wstring query_oa3_product_key() {
    std::string error;
    ComPtr<IWbemServices> services;
    if (!connect_wmi(services, error))
      return {};

    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(
        L"SELECT OA3xOriginalProductKey FROM SoftwareLicensingService");
    if (lang == nullptr || query == nullptr) {
      if (lang != nullptr)
        SysFreeString(lang);
      if (query != nullptr)
        SysFreeString(query);
      return {};
    }

    ComPtr<IEnumWbemClassObject> enumerator;
    const HRESULT hr = services->ExecQuery(
        lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
        nullptr, enumerator.put());
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr))
      return {};

    IWbemClassObject *raw_obj = nullptr;
    ULONG returned = 0;
    if (FAILED(enumerator->Next(WBEM_INFINITE, 1, &raw_obj, &returned)) ||
        returned == 0 || raw_obj == nullptr) {
      return {};
    }

    ComPtr<IWbemClassObject> obj;
    *obj.put() = raw_obj;

    VARIANT key_var;
    VariantInit(&key_var);
    std::wstring oa3_key;
    if (SUCCEEDED(obj->Get(L"OA3xOriginalProductKey", 0, &key_var, nullptr,
                           nullptr)) &&
        key_var.vt == VT_BSTR && key_var.bstrVal != nullptr) {
      oa3_key.assign(key_var.bstrVal, SysStringLen(key_var.bstrVal));
    }
    VariantClear(&key_var);
    return oa3_key;
  }

  void run_slmgr(const std::wstring &args, const char *step_label) {
    const std::wstring slmgr_path = SystemToolPath(L"slmgr.vbs");
    const std::wstring cscript_args =
        L"//B //Nologo \"" + slmgr_path + L"\" " + args;
    DWORD exit_code = 0;
    std::string output;
    std::string error;
    if (!RunSystemTool(L"cscript.exe", cscript_args, exit_code, output,
                       error)) {
      log_event(std::format("[Warning] {}: {}", step_label, error));
      return;
    }
    if (exit_code != 0) {
      log_event(std::format("[Warning] {} returned exit code {}.", step_label,
                            exit_code));
    }
  }

  void perform_check(bool auto_activate_if_needed) {
    bool is_activated = false;
    std::string detail;
    std::string edition;
    std::string error;
    if (!query_windows_activation(is_activated, detail, edition, error)) {
      log_event("[Error] " + error);
      set_snapshot(ActivationState::error, "Unable to check");
      return;
    }

    if (is_activated) {
      log_event(std::format("Windows is activated ({}).",
                            edition.empty() ? "Licensed" : edition));
      set_snapshot(ActivationState::activated, "Activated", edition);
      return;
    }

    log_event(std::format("Windows is not activated ({}).", detail));
    if (!auto_activate_if_needed) {
      set_snapshot(ActivationState::not_activated,
                   std::format("Not Activated ({})", detail), edition);
      return;
    }

    set_snapshot(ActivationState::activating, "Activating...", edition);
    perform_activation();
  }

  void perform_activation() {
    log_event("Attempting automatic Windows activation...");

    const std::wstring oa3_key = query_oa3_product_key();
    if (!oa3_key.empty()) {
      const std::wstring tail =
          oa3_key.size() >= 5 ? oa3_key.substr(oa3_key.size() - 5) : oa3_key;
      log_event(std::format(
          "Found embedded OEM product key (ending in {}); installing key...",
          WideToUtf8(tail.c_str())));
      run_slmgr(L"/ipk " + oa3_key, "Installing OEM product key");
      run_slmgr(L"/ato", "Activating with OEM key");

      bool activated_now = false;
      std::string detail;
      std::string edition;
      std::string err;
      if (query_windows_activation(activated_now, detail, edition, err) &&
          activated_now) {
        log_event("Windows activated using embedded OEM product key.");
        set_snapshot(ActivationState::activated, "Activated", edition);
        return;
      }
    }

    if (SystemToolExists(L"clipup.exe")) {
      log_event("Refreshing digital license entitlement (clipup.exe)...");
      DWORD exit_code = 0;
      std::string output;
      std::string error;
      if (!RunSystemTool(L"clipup.exe", L"-v -o", exit_code, output, error)) {
        log_event(std::format("[Warning] clipup.exe: {}", error));
      }
    }

    log_event("Running online activation (slmgr.vbs /ato)...");
    run_slmgr(L"/ato", "Online activation");

    bool activated_after = false;
    std::string detail;
    std::string edition;
    std::string error;
    if (!query_windows_activation(activated_after, detail, edition, error)) {
      log_event("[Error] " + error);
      set_snapshot(ActivationState::error, "Unable to verify");
      return;
    }

    if (activated_after) {
      log_event("Windows activated successfully.");
      set_snapshot(ActivationState::activated, "Activated", edition);
    } else {
      log_event(std::format("Windows activation did not complete ({}).",
                            detail));
      set_snapshot(ActivationState::not_activated,
                   std::format("Not Activated ({})", detail), edition);
    }
  }

  void simulate_activation(Command cmd) {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    if (cmd == Command::check) {
      log_event("[Fake mode] Simulated Windows status: Not Activated.");
      set_snapshot(ActivationState::not_activated, "Not Activated (Simulated)",
                   "Windows 11 Pro");
      return;
    }

    if (cmd == Command::check_and_activate) {
      log_event("[Fake mode] Simulated Windows status: Not Activated.");
      set_snapshot(ActivationState::activating, "Activating...",
                   "Windows 11 Pro");
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    log_event("[Fake mode] Simulated Windows activation succeeded.");
    set_snapshot(ActivationState::activated, "Activated (Simulated)",
                 "Windows 11 Pro");
  }

  void run() {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_ok = SUCCEEDED(com_hr);

    while (true) {
      Command next = Command::none;
      bool use_fake_mode = false;
      {
        std::unique_lock lock(mutex);
        condition.wait(lock,
                       [this] { return stopping || command != Command::none; });
        if (stopping)
          break;
        next = command;
        command = Command::none;
        use_fake_mode = fake_mode;
      }

      if (use_fake_mode) {
        simulate_activation(next);
      } else if (!com_ok) {
        log_event(FormatHresult("COM initialization", com_hr));
        set_snapshot(ActivationState::error, "COM error");
      } else if (next == Command::activate) {
        perform_activation();
      } else {
        perform_check(next == Command::check_and_activate);
      }
    }

    if (com_ok)
      CoUninitialize();
  }

  mutable std::mutex mutex;
  std::condition_variable condition;
  std::thread worker;
  bool stopping = false;
  bool fake_mode = false;
  Command command = Command::none;
  ActivationSnapshot snapshot;
};

ActivationManager::ActivationManager() : impl(std::make_unique<Impl>()) {}

ActivationManager::~ActivationManager() = default;

void ActivationManager::check_status(bool auto_activate_if_needed) {
  impl->check_status(auto_activate_if_needed);
}

void ActivationManager::activate() { impl->activate(); }

void ActivationManager::set_fake_mode(bool enabled) {
  impl->set_fake_mode(enabled);
}

ActivationSnapshot ActivationManager::snapshot() const {
  return impl->snapshot_copy();
}

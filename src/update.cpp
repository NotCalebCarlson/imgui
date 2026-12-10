#include <windows.h>
#include <wuapi.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>

#include <oleauto.h>

#include "counter.h"
#include "log.h"
#include "update.h"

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

  void attach(T *pointer) {
    reset();
    value = pointer;
  }

  void reset() {
    if (value != nullptr) {
      value->Release();
      value = nullptr;
    }
  }

private:
  T *value = nullptr;
};

class AutomationCallback final : public IDispatch {
public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **object) override {
    if (object == nullptr)
      return E_POINTER;
    *object = nullptr;
    if (IsEqualIID(id, IID_IUnknown) || IsEqualIID(id, IID_IDispatch)) {
      *object = static_cast<IDispatch *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return InterlockedIncrement(&references);
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = InterlockedDecrement(&references);
    if (remaining == 0)
      delete this;
    return remaining;
  }

  HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *count) override {
    if (count == nullptr)
      return E_POINTER;
    *count = 0;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID,
                                        ITypeInfo **type_info) override {
    if (type_info == nullptr)
      return E_POINTER;
    *type_info = nullptr;
    return DISP_E_BADINDEX;
  }

  HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID id, LPOLESTR *, UINT count,
                                          LCID, DISPID *dispatch_ids) override {
    if (dispatch_ids == nullptr)
      return E_POINTER;
    if (!IsEqualIID(id, IID_NULL))
      return DISP_E_UNKNOWNINTERFACE;
    for (UINT index = 0; index < count; ++index)
      dispatch_ids[index] = DISPID_VALUE;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Invoke(DISPID dispatch_id, REFIID id, LCID, WORD,
                                   DISPPARAMS *, VARIANT *, EXCEPINFO *,
                                   UINT *) override {
    if (!IsEqualIID(id, IID_NULL))
      return DISP_E_UNKNOWNINTERFACE;
    return dispatch_id == DISPID_VALUE ? S_OK : DISP_E_MEMBERNOTFOUND;
  }

private:
  volatile LONG references = 1;
};

std::string FormatHresult(const char *operation, HRESULT result) {
  return std::format("{} failed (HRESULT 0x{:08X})", operation,
                     static_cast<unsigned long>(result));
}

std::string BstrToUtf8(BSTR value) {
  if (value == nullptr)
    return {};
  const int length = SysStringLen(value);
  if (length == 0)
    return {};

  const int required = WideCharToMultiByte(CP_UTF8, 0, value, length, nullptr,
                                           0, nullptr, nullptr);
  if (required == 0)
    return {};

  std::string result(static_cast<std::size_t>(required), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value, length, result.data(), required,
                      nullptr, nullptr);
  return result;
}

bool ContainsWordCaseInsensitive(std::string_view haystack,
                                 std::string_view word) {
  if (word.empty() || haystack.size() < word.size())
    return false;

  auto is_word_char = [](unsigned char ch) {
    return std::isalnum(ch) != 0;
  };

  for (std::size_t pos = 0; pos + word.size() <= haystack.size(); ++pos) {
    bool match = true;
    for (std::size_t offset = 0; offset < word.size(); ++offset) {
      const auto a =
          static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(haystack[pos + offset])));
      const auto b =
          static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(word[offset])));
      if (a != b) {
        match = false;
        break;
      }
    }
    if (!match)
      continue;

    const bool left_ok =
        pos == 0 || !is_word_char(static_cast<unsigned char>(haystack[pos - 1]));
    const bool right_ok =
        pos + word.size() == haystack.size() ||
        !is_word_char(static_cast<unsigned char>(haystack[pos + word.size()]));
    if (left_ok && right_ok)
      return true;
  }
  return false;
}

} // namespace

class UpdateManager::Impl {
public:
  Impl() : worker([this] { run(); }) {}

  ~Impl() {
    {
      std::lock_guard lock(mutex);
      stopping = true;
      cancel_requested = true;
    }
    condition.notify_one();
    worker.join();
  }

  void check_for_updates(bool install_when_found) {
    {
      std::lock_guard lock(mutex);
      if (is_busy(snapshot.operation))
        return;
      command = Command::check;
      cancel_requested = false;
      auto_install_after_search = install_when_found;
      counter.start_counter();
      snapshot = UpdateSnapshot{};
      snapshot.operation = UpdateTaskState::searching;
      snapshot.message =
          "Searching Windows Update for software and driver updates...";
    }
    log_event("Update check requested.");
    condition.notify_one();
  }

  void install_all_updates() {
    std::size_t count = 0;
    {
      std::lock_guard lock(mutex);
      if (snapshot.operation != UpdateTaskState::ready ||
          snapshot.updates.empty())
        return;
      count = snapshot.updates.size();
      command = Command::install;
      cancel_requested = false;
      auto_install_after_search = false;
      counter.start_counter();
      snapshot.operation = UpdateTaskState::downloading;
      snapshot.message = "Downloading updates...";
      snapshot.progress = 0;
      snapshot.active_install_index = -1;
      std::fill(snapshot.install_progress.begin(),
                snapshot.install_progress.end(), 0);
      std::fill(snapshot.install_results.begin(),
                snapshot.install_results.end(), UpdateItemResult::pending);
    }
    log_event(std::format("Installation requested for {} update(s).", count));
    condition.notify_one();
  }

  void cancel() {
    std::string operation;
    {
      std::lock_guard lock(mutex);
      if (is_busy(snapshot.operation) && !cancel_requested) {
        cancel_requested = true;
        operation = snapshot.message;
        snapshot.message = "Cancellation requested...";
      }
    }
    condition.notify_one();
    if (!operation.empty())
      log_event(std::format("Cancellation requested while {}.", operation));
  }

  void set_fake_mode(bool enabled, bool simulate_resumed) {
    std::lock_guard lock(mutex);
    fake_mode = enabled;
    fake_resumed = simulate_resumed;
  }

  UpdateSnapshot snapshot_copy() const {
    std::lock_guard lock(mutex);
    return snapshot;
  }

  std::string elapsed() const {
    std::lock_guard lock(mutex);
    return counter.update();
  }

private:
  enum class Command { none, check, install };

  static bool is_busy(UpdateTaskState operation) {
    return operation == UpdateTaskState::searching ||
           operation == UpdateTaskState::downloading ||
           operation == UpdateTaskState::installing;
  }

  bool cancellation_requested() const {
    std::lock_guard lock(mutex);
    return cancel_requested || stopping;
  }

  bool is_stopping() const {
    std::lock_guard lock(mutex);
    return stopping;
  }

  bool wait_for_fake_step() {
    std::unique_lock lock(mutex);
    condition.wait_for(lock, std::chrono::milliseconds(100),
                       [this] { return stopping || cancel_requested; });
    return !stopping && !cancel_requested;
  }

  static void log_event(const std::string &message) {
    application_log.append("[Updates] " + message + "\n");
  }

  void set_status(UpdateTaskState operation, std::string message,
                  int progress = 0, bool reboot_needed = false) {
    const std::string log_message = message;
    {
      std::lock_guard lock(mutex);
      snapshot.operation = operation;
      snapshot.message = std::move(message);
      snapshot.progress = progress;
      snapshot.reboot_required = reboot_needed;
      if (operation == UpdateTaskState::failed ||
          operation == UpdateTaskState::cancelled)
        auto_install_after_search = false;
    }
    if (operation == UpdateTaskState::failed)
      application_log.append("[Updates] " + log_message + "\n");
  }

  void set_progress(std::string message, int progress) {
    std::lock_guard lock(mutex);
    snapshot.message = std::move(message);
    snapshot.progress = progress;
  }

  void set_updates(std::vector<std::string> titles) {
    std::lock_guard lock(mutex);
    snapshot.download_progress.assign(titles.size(), 0);
    snapshot.install_progress.assign(titles.size(), 0);
    snapshot.install_results.assign(titles.size(), UpdateItemResult::pending);
    snapshot.active_install_index = -1;
    snapshot.updates = std::move(titles);
  }

  void set_download_progress(LONG current_index, LONG percent) {
    std::lock_guard lock(mutex);
    if (current_index < 0 || static_cast<std::size_t>(current_index) >=
                                 snapshot.download_progress.size())
      return;

    for (LONG index = 0; index < current_index; ++index)
      snapshot.download_progress[static_cast<std::size_t>(index)] = 100;
    snapshot.download_progress[static_cast<std::size_t>(current_index)] =
        std::clamp(percent, 0L, 100L);
  }

  void complete_download_progress() {
    std::lock_guard lock(mutex);
    std::fill(snapshot.download_progress.begin(),
              snapshot.download_progress.end(), 100);
  }

  void set_install_progress(LONG current_index, LONG percent) {
    std::lock_guard lock(mutex);
    if (current_index < 0 || static_cast<std::size_t>(current_index) >=
                                 snapshot.install_progress.size())
      return;

    snapshot.active_install_index = static_cast<int>(current_index);
    for (LONG index = 0; index < current_index; ++index) {
      const auto idx = static_cast<std::size_t>(index);
      snapshot.install_progress[idx] = 100;
      if (snapshot.install_results[idx] == UpdateItemResult::pending)
        snapshot.install_results[idx] = UpdateItemResult::succeeded;
    }
    snapshot.install_progress[static_cast<std::size_t>(current_index)] =
        std::clamp(percent, 0L, 100L);
  }

  void set_item_install_result(LONG index, UpdateItemResult result) {
    std::lock_guard lock(mutex);
    if (index < 0 ||
        static_cast<std::size_t>(index) >= snapshot.install_results.size())
      return;
    snapshot.install_results[static_cast<std::size_t>(index)] = result;
    if (result != UpdateItemResult::pending)
      snapshot.install_progress[static_cast<std::size_t>(index)] = 100;
  }

  void complete_install_progress(UpdateItemResult default_result) {
    std::lock_guard lock(mutex);
    snapshot.active_install_index = -1;
    std::fill(snapshot.install_progress.begin(),
              snapshot.install_progress.end(), 100);
    for (auto &item : snapshot.install_results) {
      if (item == UpdateItemResult::pending)
        item = default_result;
    }
  }

  static UpdateItemResult map_result_code(OperationResultCode code) {
    switch (code) {
    case orcSucceeded:
      return UpdateItemResult::succeeded;
    case orcSucceededWithErrors:
      return UpdateItemResult::succeeded_with_errors;
    case orcAborted:
      return UpdateItemResult::aborted;
    case orcFailed:
      return UpdateItemResult::failed;
    default:
      return UpdateItemResult::pending;
    }
  }

  void set_accepted_eulas(std::vector<UpdateSnapshot::Eula> eulas) {
    std::lock_guard lock(mutex);
    snapshot.accepted_eulas = std::move(eulas);
  }

  void finish_search(LONG count, bool pending_reboot = false) {
    bool schedule_install = false;
    {
      std::lock_guard lock(mutex);
      snapshot.operation =
          count == 0 ? UpdateTaskState::completed : UpdateTaskState::ready;
      snapshot.reboot_required = (count == 0 && pending_reboot);
      if (count == 0) {
        snapshot.message =
            pending_reboot
                ? "No available updates were found, but a restart is pending."
                : "No available updates were found.";
      } else {
        snapshot.message = std::format("Found {} available update(s).", count);
      }
      snapshot.progress = 0;
      schedule_install = auto_install_after_search && count > 0;
      auto_install_after_search = false;
      if (schedule_install) {
        command = Command::install;
        snapshot.operation = UpdateTaskState::downloading;
        snapshot.message = "Downloading updates...";
      }
    }

    if (count == 0) {
      log_event(pending_reboot
                    ? "Search completed; no updates found, but a restart is pending."
                    : "Search completed; no applicable updates were found.");
    } else {
      log_event(
          std::format("Search completed; {} update(s) are available.", count));
    }
    if (schedule_install) {
      log_event("Automatically proceeding to download and install updates.");
      condition.notify_one();
    }
  }

  void add_accepted_eula(const std::string &title, const std::string &text) {
    if (text.empty())
      return;
    std::lock_guard lock(mutex);
    const auto exists = std::find_if(
        snapshot.accepted_eulas.begin(), snapshot.accepted_eulas.end(),
        [&title, &text](const UpdateSnapshot::Eula &eula) {
          return eula.title == title && eula.text == text;
        });
    if (exists == snapshot.accepted_eulas.end())
      snapshot.accepted_eulas.push_back({title, text});
  }

  void cache_accepted_eula(IUpdate *update, const std::string &title) {
    BSTR eula_text = nullptr;
    const HRESULT hr = update->get_EulaText(&eula_text);
    if (FAILED(hr)) {
      log_event(std::format("Could not read the accepted license for '{}'. {}",
                            title,
                            FormatHresult("Reading update license", hr)));
      return;
    }
    const std::string text = BstrToUtf8(eula_text);
    SysFreeString(eula_text);
    if (text.empty()) {
      log_event(std::format("No license text is available for '{}'.", title));
      return;
    }
    add_accepted_eula(title, text);
  }

  bool initialize_com() {
    log_event("Initializing the Windows Update COM session.");
    const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(result)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("COM initialization", result));
      return false;
    }
    com_initialized = true;

    CLSID session_class{};
    HRESULT hr = CLSIDFromProgID(L"Microsoft.Update.Session", &session_class);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Locating Windows Update Agent", hr));
      CoUninitialize();
      com_initialized = false;
      return false;
    }

    hr = CoCreateInstance(session_class, nullptr, CLSCTX_INPROC_SERVER,
                          __uuidof(IUpdateSession),
                          reinterpret_cast<void **>(session.put()));
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Creating Windows Update session", hr));
      session.reset();
      CoUninitialize();
      com_initialized = false;
      return false;
    }
    return true;
  }

  void run() {
    while (true) {
      Command next;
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
        if (next == Command::check)
          simulate_search();
        else if (next == Command::install)
          simulate_download_and_install();
      } else {
        if (!session && !initialize_com())
          continue;

        if (next == Command::check)
          search_updates();
        else if (next == Command::install)
          download_and_install();
      }

      if (is_stopping())
        break;
    }

    updates.reset();
    session.reset();
    if (com_initialized)
      CoUninitialize();
  }

  bool query_system_reboot_pending() const {
    CLSID sys_info_class{};
    if (FAILED(CLSIDFromProgID(L"Microsoft.Update.SystemInfo", &sys_info_class)))
      return false;

    ComPtr<ISystemInformation> sys_info;
    if (FAILED(CoCreateInstance(sys_info_class, nullptr, CLSCTX_INPROC_SERVER,
                                __uuidof(ISystemInformation),
                                reinterpret_cast<void **>(sys_info.put()))))
      return false;

    VARIANT_BOOL reboot_pending = VARIANT_FALSE;
    if (FAILED(sys_info->get_RebootRequired(&reboot_pending)))
      return false;
    return reboot_pending == VARIANT_TRUE;
  }

  void simulate_search() {
    log_event("Starting simulated update search.");
    for (int step = 1; step <= 8; ++step) {
      if (!wait_for_fake_step()) {
        set_status(UpdateTaskState::cancelled, "Update search cancelled.");
        log_event("Simulated update search cancelled.");
        return;
      }
      set_progress("Searching for updates...", step * 12);
    }

    bool resumed = false;
    {
      std::lock_guard lock(mutex);
      resumed = fake_resumed;
    }

    if (resumed) {
      set_updates({});
      set_accepted_eulas({});
      finish_search(0, false);
      return;
    }

    std::vector<std::string> titles{
        "2026-10 Cumulative Update for Windows 11 (KB5034123)",
        "Security Intelligence Update for Microsoft Defender Antivirus",
        "Intel Corporation - Display - 31.0.101.5590",
        "Realtek Semiconductor Corp. - Net - 10.70.101.2024"};
    std::vector<UpdateSnapshot::Eula> eulas;
    set_updates(std::move(titles));
    set_accepted_eulas(std::move(eulas));
    finish_search(4);
  }

  void simulate_download_and_install() {
    std::vector<std::string> titles;
    {
      std::lock_guard lock(mutex);
      titles = snapshot.updates;
    }
    if (titles.empty()) {
      set_status(UpdateTaskState::failed,
                 "No simulated update results are available.");
      return;
    }

    std::vector<UpdateSnapshot::Eula> eulas;
    eulas.reserve(titles.size());
    log_event(std::format("Accepting simulated licenses for {} update(s).",
                          titles.size()));
    for (const std::string &title : titles) {
      log_event(std::format("Preparing simulated update: {}", title));
      log_event(std::format("Simulated license agreement accepted: {}", title));
      eulas.push_back(
          {title, "Sample license text for fake mode. No real license was "
                  "accepted."});
    }
    set_accepted_eulas(std::move(eulas));

    log_event(std::format("Starting simulated download of {} update(s).",
                          titles.size()));
    for (std::size_t index = 0; index < titles.size(); ++index) {
      for (int percent = 10; percent <= 100; percent += 10) {
        if (!wait_for_fake_step()) {
          set_status(UpdateTaskState::cancelled,
                     "Simulated update download cancelled.");
          log_event("Simulated update download cancelled.");
          return;
        }
        set_download_progress(static_cast<LONG>(index), percent);
        const int overall = static_cast<int>(
            (index * 100 + static_cast<std::size_t>(percent)) / titles.size());
        set_progress("Downloading updates...", overall);
      }
    }
    complete_download_progress();
    log_event("Simulated updates downloaded successfully.");

    set_status(UpdateTaskState::installing, "Installing updates...", 0);
    log_event(std::format("Starting simulated installation of {} update(s).",
                          titles.size()));
    for (std::size_t index = 0; index < titles.size(); ++index) {
      for (int percent = 0; percent <= 100; percent += 20) {
        if (!wait_for_fake_step()) {
          set_status(UpdateTaskState::cancelled,
                     "Simulated update installation cancelled.");
          log_event("Simulated update installation cancelled.");
          return;
        }
        set_install_progress(static_cast<LONG>(index), percent);
        const int overall = static_cast<int>(
            (index * 100 + static_cast<std::size_t>(percent)) / titles.size());
        set_progress("Installing updates...", overall);
      }
      set_item_install_result(static_cast<LONG>(index),
                              UpdateItemResult::succeeded);
    }
    complete_install_progress(UpdateItemResult::succeeded);

    set_status(UpdateTaskState::completed,
               "Simulated updates installed successfully. A restart is required.",
               100, true);
    log_event("Simulated updates installed successfully. A restart is required.");
  }

  bool is_preview_update(IUpdate *update, const std::string &title) const {
    VARIANT_BOOL is_beta = VARIANT_FALSE;
    if (SUCCEEDED(update->get_IsBeta(&is_beta)) && is_beta == VARIANT_TRUE)
      return true;

    if (ContainsWordCaseInsensitive(title, "preview"))
      return true;

    ComPtr<ICategoryCollection> categories;
    if (SUCCEEDED(update->get_Categories(categories.put())) && categories) {
      LONG cat_count = 0;
      if (SUCCEEDED(categories->get_Count(&cat_count))) {
        for (LONG idx = 0; idx < cat_count; ++idx) {
          ComPtr<ICategory> category;
          if (FAILED(categories->get_Item(idx, category.put())) || !category)
            continue;
          BSTR cat_name = nullptr;
          if (SUCCEEDED(category->get_Name(&cat_name)) && cat_name != nullptr) {
            const std::string name = BstrToUtf8(cat_name);
            SysFreeString(cat_name);
            if (ContainsWordCaseInsensitive(name, "preview"))
              return true;
          }
        }
      }
    }
    return false;
  }

  std::string update_unique_key(IUpdate *update,
                                const std::string &fallback_title) const {
    ComPtr<IUpdateIdentity> identity;
    if (SUCCEEDED(update->get_Identity(identity.put())) && identity) {
      BSTR update_id = nullptr;
      LONG revision = 0;
      if (SUCCEEDED(identity->get_UpdateID(&update_id)) &&
          update_id != nullptr) {
        std::string key = BstrToUtf8(update_id);
        SysFreeString(update_id);
        if (SUCCEEDED(identity->get_RevisionNumber(&revision)))
          key += ":" + std::to_string(revision);
        return key;
      }
    }
    return "title:" + fallback_title;
  }

  bool register_microsoft_update_service(BSTR service_id) const {
    CLSID mgr_clsid{};
    if (FAILED(CLSIDFromProgID(L"Microsoft.Update.ServiceManager", &mgr_clsid)))
      return false;

    ComPtr<IDispatch> service_manager;
    if (FAILED(CoCreateInstance(
            mgr_clsid, nullptr, CLSCTX_INPROC_SERVER, IID_IDispatch,
            reinterpret_cast<void **>(service_manager.put())))) {
      return false;
    }

    LPOLESTR method_name = const_cast<LPOLESTR>(L"AddService2");
    DISPID disp_id = DISPID_UNKNOWN;
    if (FAILED(service_manager->GetIDsOfNames(IID_NULL, &method_name, 1,
                                              LOCALE_USER_DEFAULT, &disp_id))) {
      return false;
    }

    // AddServiceFlag: asfAllowPendingRegistration (1) |
    // asfAllowOnlineRegistration (2) | asfRegisterServiceWithAU (4).
    constexpr LONG kAddServiceFlags = 1 | 2 | 4;
    VARIANT args[3];
    for (auto &arg : args)
      VariantInit(&arg);

    // IDispatch arguments are passed in reverse order.
    args[0].vt = VT_BSTR;
    args[0].bstrVal = SysAllocString(L"");
    args[1].vt = VT_I4;
    args[1].lVal = kAddServiceFlags;
    args[2].vt = VT_BSTR;
    args[2].bstrVal = SysAllocString(service_id);

    DISPPARAMS params{};
    params.rgvarg = args;
    params.cArgs = 3;

    VARIANT result;
    VariantInit(&result);
    const HRESULT hr = service_manager->Invoke(
        disp_id, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &params,
        &result, nullptr, nullptr);

    VariantClear(&result);
    for (auto &arg : args)
      VariantClear(&arg);
    return SUCCEEDED(hr);
  }

  void configure_search_service(IUpdateSearcher *searcher) const {
    constexpr wchar_t kMicrosoftUpdateServiceId[] =
        L"7971f918-a847-4430-9279-4a52d1efe18d";

    BSTR service_id = SysAllocString(kMicrosoftUpdateServiceId);
    if (service_id != nullptr) {
      if (register_microsoft_update_service(service_id) &&
          SUCCEEDED(searcher->put_ServerSelection(ssOthers)) &&
          SUCCEEDED(searcher->put_ServiceID(service_id))) {
        SysFreeString(service_id);
        log_event("Searching against Microsoft Update service.");
        return;
      }
      SysFreeString(service_id);
    }

    if (SUCCEEDED(searcher->put_ServerSelection(ssWindowsUpdate))) {
      log_event("Searching against public Windows Update service.");
    } else {
      log_event("Using default Windows Update service selection.");
    }
  }

  bool run_search_query(IUpdateSearcher *searcher, const wchar_t *criteria_text,
                        ComPtr<IUpdateCollection> &result_updates,
                        bool &was_cancelled, std::string &error_message) {
    was_cancelled = false;
    BSTR criteria = SysAllocString(criteria_text);
    if (criteria == nullptr) {
      error_message = "Could not allocate Windows Update search criteria.";
      return false;
    }

    VARIANT state;
    VariantInit(&state);
    ComPtr<IDispatch> callback;
    callback.attach(new (std::nothrow) AutomationCallback());
    if (!callback) {
      SysFreeString(criteria);
      error_message = "Could not create update search callback.";
      return false;
    }

    ComPtr<ISearchJob> job;
    HRESULT hr = searcher->BeginSearch(criteria, callback.get(), state, job.put());
    SysFreeString(criteria);
    if (FAILED(hr)) {
      error_message = FormatHresult("Starting update search", hr);
      return false;
    }

    bool abort_requested = false;
    while (true) {
      VARIANT_BOOL completed = VARIANT_FALSE;
      hr = job->get_IsCompleted(&completed);
      if (FAILED(hr)) {
        job->RequestAbort();
        error_message = FormatHresult("Checking search progress", hr);
        return false;
      }
      if (completed == VARIANT_TRUE)
        break;
      if (cancellation_requested() && !abort_requested) {
        job->RequestAbort();
        abort_requested = true;
      }
      Sleep(200);
    }

    if (cancellation_requested()) {
      log_event("Stopping the update search.");
      ComPtr<ISearchResult> cancelled_result;
      const HRESULT end_result =
          searcher->EndSearch(job.get(), cancelled_result.put());
      job->CleanUp();
      error_message =
          FAILED(end_result)
              ? "Update search cancelled. " +
                    FormatHresult("Finishing cancelled search", end_result)
              : "Update search cancelled.";
      was_cancelled = true;
      return false;
    }

    ComPtr<ISearchResult> result;
    hr = searcher->EndSearch(job.get(), result.put());
    job->CleanUp();
    if (FAILED(hr)) {
      error_message = FormatHresult("Finishing update search", hr);
      return false;
    }

    hr = result->get_Updates(result_updates.put());
    if (FAILED(hr)) {
      error_message = FormatHresult("Reading search results", hr);
      return false;
    }
    return true;
  }

  void collect_updates(IUpdateCollection *source,
                       IUpdateCollection *destination,
                       std::unordered_set<std::string> &seen_keys,
                       std::vector<std::string> &titles,
                       std::vector<UpdateSnapshot::Eula> &accepted_eulas) {
    if (source == nullptr)
      return;

    LONG count = 0;
    if (FAILED(source->get_Count(&count)))
      return;

    for (LONG index = 0; index < count; ++index) {
      ComPtr<IUpdate> update;
      HRESULT hr = source->get_Item(index, update.put());
      if (FAILED(hr) || !update) {
        log_event(FormatHresult("Reading update details", hr));
        continue;
      }

      BSTR title = nullptr;
      std::string title_utf8 = "Update title unavailable";
      hr = update->get_Title(&title);
      if (FAILED(hr)) {
        log_event(FormatHresult("Reading update title", hr));
      } else {
        title_utf8 = BstrToUtf8(title);
        SysFreeString(title);
      }

      const std::string key = update_unique_key(update.get(), title_utf8);
      if (!seen_keys.insert(key).second)
        continue;

      if (is_preview_update(update.get(), title_utf8)) {
        log_event(std::format("Skipping preview update: {}", title_utf8));
        continue;
      }

      LONG added_index = 0;
      hr = destination->Add(update.get(), &added_index);
      if (FAILED(hr)) {
        log_event(std::format("Could not queue '{}'. {}", title_utf8,
                              FormatHresult("Adding update to collection", hr)));
        continue;
      }

      titles.push_back(title_utf8);
      log_event(std::format("Available update: {}", titles.back()));

      VARIANT_BOOL eula_accepted = VARIANT_FALSE;
      const HRESULT eula_status = update->get_EulaAccepted(&eula_accepted);
      if (FAILED(eula_status)) {
        log_event(std::format(
            "Could not check license status for '{}'. {}", titles.back(),
            FormatHresult("Checking update license status", eula_status)));
      } else if (eula_accepted == VARIANT_TRUE) {
        BSTR eula_text = nullptr;
        const HRESULT text_status = update->get_EulaText(&eula_text);
        if (FAILED(text_status)) {
          log_event(std::format(
              "Could not read the accepted license for '{}'. {}", titles.back(),
              FormatHresult("Reading update license", text_status)));
        } else {
          std::string text = BstrToUtf8(eula_text);
          SysFreeString(eula_text);
          if (!text.empty())
            accepted_eulas.push_back({titles.back(), std::move(text)});
        }
      }
    }
  }

  void search_updates() {
    log_event("Preparing the online update search.");
    updates.reset();
    ComPtr<IUpdateSearcher> searcher;
    HRESULT hr = session->CreateUpdateSearcher(searcher.put());
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Creating update searcher", hr));
      return;
    }

    hr = searcher->put_Online(VARIANT_TRUE);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Enabling online update search", hr));
      return;
    }
    configure_search_service(searcher.get());
    log_event("Online update searcher is ready.");

    CLSID coll_clsid{};
    hr = CLSIDFromProgID(L"Microsoft.Update.UpdateColl", &coll_clsid);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Locating update collection", hr));
      return;
    }
    ComPtr<IUpdateCollection> combined_updates;
    hr = CoCreateInstance(coll_clsid, nullptr, CLSCTX_INPROC_SERVER,
                          __uuidof(IUpdateCollection),
                          reinterpret_cast<void **>(combined_updates.put()));
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Creating update collection", hr));
      return;
    }

    std::unordered_set<std::string> seen_keys;
    std::vector<std::string> titles;
    std::vector<UpdateSnapshot::Eula> accepted_eulas;

    log_event("Searching for standard Windows and driver updates...");
    ComPtr<IUpdateCollection> primary_results;
    bool cancelled = false;
    std::string error_message;
    if (!run_search_query(searcher.get(), L"IsInstalled=0 and IsHidden=0",
                          primary_results, cancelled, error_message)) {
      if (cancelled) {
        set_status(UpdateTaskState::cancelled, error_message);
        return;
      }
      // Fall back to public Windows Update if Microsoft Update service query failed.
      ServerSelection selection = ssDefault;
      if (SUCCEEDED(searcher->get_ServerSelection(&selection)) &&
          selection == ssOthers &&
          SUCCEEDED(searcher->put_ServerSelection(ssWindowsUpdate))) {
        log_event(std::format(
            "{}; retrying with public Windows Update service.", error_message));
        error_message.clear();
        if (!run_search_query(searcher.get(), L"IsInstalled=0 and IsHidden=0",
                              primary_results, cancelled, error_message)) {
          set_status(cancelled ? UpdateTaskState::cancelled
                               : UpdateTaskState::failed,
                     error_message);
          return;
        }
      } else {
        set_status(UpdateTaskState::failed, error_message);
        return;
      }
    }
    collect_updates(primary_results.get(), combined_updates.get(), seen_keys,
                    titles, accepted_eulas);

    log_event("Searching for optional and additional updates...");
    ComPtr<IUpdateCollection> optional_results;
    error_message.clear();
    if (!run_search_query(searcher.get(),
                          L"IsInstalled=0 and IsHidden=0 and BrowseOnly=1",
                          optional_results, cancelled, error_message)) {
      if (cancelled) {
        set_status(UpdateTaskState::cancelled, error_message);
        return;
      }
      // Non-fatal if optional/BrowseOnly query isn't supported; keep primary results.
      log_event(std::format(
          "Optional update query skipped ({}); continuing with standard results.",
          error_message));
    } else {
      collect_updates(optional_results.get(), combined_updates.get(), seen_keys,
                      titles, accepted_eulas);
    }

    combined_updates->AddRef();
    updates.attach(combined_updates.get());

    const LONG count = static_cast<LONG>(titles.size());
    set_updates(std::move(titles));
    set_accepted_eulas(std::move(accepted_eulas));
    const bool pending_reboot = count == 0 && query_system_reboot_pending();
    finish_search(count, pending_reboot);
  }

  bool wait_for_download(IDownloadJob *job) {
    bool abort_requested = false;
    while (true) {
      VARIANT_BOOL completed = VARIANT_FALSE;
      HRESULT hr = job->get_IsCompleted(&completed);
      if (FAILED(hr)) {
        job->RequestAbort();
        set_status(UpdateTaskState::failed,
                   FormatHresult("Checking download progress", hr));
        return false;
      }

      ComPtr<IDownloadProgress> progress;
      hr = job->GetProgress(progress.put());
      if (SUCCEEDED(hr)) {
        LONG percent = 0;
        if (SUCCEEDED(progress->get_PercentComplete(&percent))) {
          set_progress("Downloading updates...", percent);
        }

        LONG current_index = -1;
        LONG current_percent = 0;
        if (SUCCEEDED(progress->get_CurrentUpdateIndex(&current_index)) &&
            SUCCEEDED(
                progress->get_CurrentUpdatePercentComplete(&current_percent))) {
          set_download_progress(current_index, current_percent);
        }
      }

      if (completed == VARIANT_TRUE)
        return true;
      if (cancellation_requested() && !abort_requested) {
        log_event("Requesting cancellation of the update download.");
        job->RequestAbort();
        abort_requested = true;
      }
      Sleep(200);
    }
  }

  bool wait_for_installation(IInstallationJob *job) {
    bool abort_requested = false;
    while (true) {
      VARIANT_BOOL completed = VARIANT_FALSE;
      HRESULT hr = job->get_IsCompleted(&completed);
      if (FAILED(hr)) {
        job->RequestAbort();
        set_status(UpdateTaskState::failed,
                   FormatHresult("Checking installation progress", hr));
        return false;
      }

      ComPtr<IInstallationProgress> progress;
      hr = job->GetProgress(progress.put());
      if (SUCCEEDED(hr)) {
        LONG percent = 0;
        if (SUCCEEDED(progress->get_PercentComplete(&percent))) {
          set_progress("Installing updates...", percent);
        }

        LONG current_index = -1;
        LONG current_percent = 0;
        if (SUCCEEDED(progress->get_CurrentUpdateIndex(&current_index)) &&
            SUCCEEDED(
                progress->get_CurrentUpdatePercentComplete(&current_percent))) {
          set_install_progress(current_index, current_percent);
          for (LONG idx = 0; idx < current_index; ++idx) {
            ComPtr<IUpdateInstallationResult> item_result;
            if (SUCCEEDED(progress->GetUpdateResult(idx, item_result.put())) &&
                item_result) {
              OperationResultCode item_code = orcNotStarted;
              if (SUCCEEDED(item_result->get_ResultCode(&item_code))) {
                const UpdateItemResult mapped = map_result_code(item_code);
                if (mapped != UpdateItemResult::pending)
                  set_item_install_result(idx, mapped);
              }
            }
          }
        }
      }

      if (completed == VARIANT_TRUE)
        return true;
      if (cancellation_requested() && !abort_requested) {
        log_event("Requesting cancellation of update installation.");
        job->RequestAbort();
        abort_requested = true;
      }
      Sleep(200);
    }
  }

  void download_and_install() {
    if (!updates) {
      set_status(UpdateTaskState::failed,
                 "No update results are available. Check for updates first.");
      return;
    }

    LONG update_count = 0;
    HRESULT hr = updates->get_Count(&update_count);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Counting updates to install", hr));
      return;
    }

    log_event(
        std::format("Checking license status for {} update(s).", update_count));
    for (LONG index = 0; index < update_count; ++index) {
      ComPtr<IUpdate> update;
      hr = updates->get_Item(index, update.put());
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Reading update details", hr));
        return;
      }

      VARIANT_BOOL eula_accepted = VARIANT_FALSE;
      hr = update->get_EulaAccepted(&eula_accepted);
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Checking update license status", hr));
        return;
      }
      BSTR title = nullptr;
      hr = update->get_Title(&title);
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Reading update title", hr));
        return;
      }
      const std::string update_title = BstrToUtf8(title);
      SysFreeString(title);
      log_event(std::format("Preparing update: {}", update_title));

      if (eula_accepted == VARIANT_TRUE) {
        log_event(std::format("License already accepted: {}", update_title));
        cache_accepted_eula(update.get(), update_title);
        continue;
      }
      log_event(std::format("Accepting license agreement: {}", update_title));
      hr = update->AcceptEula();
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   std::format("Could not accept the license for '{}'. {}",
                               update_title,
                               FormatHresult("Accepting update license", hr)));
        return;
      }
      log_event(std::format("License agreement accepted: {}", update_title));
      cache_accepted_eula(update.get(), update_title);
    }
    log_event(
        "All update license agreements are accepted; preparing downloads.");

    ComPtr<IUpdateDownloader> downloader;
    hr = session->CreateUpdateDownloader(downloader.put());
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Creating update downloader", hr));
      return;
    }
    hr = downloader->put_Updates(updates.get());
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Preparing update downloads", hr));
      return;
    }

    VARIANT state;
    VariantInit(&state);
    ComPtr<IDispatch> download_callback;
    download_callback.attach(new (std::nothrow) AutomationCallback());
    if (!download_callback) {
      set_status(UpdateTaskState::failed,
                 "Could not create update download callback.");
      return;
    }
    ComPtr<IDownloadJob> download_job;
    log_event(std::format("Starting download of {} update(s).", update_count));
    hr = downloader->BeginDownload(download_callback.get(),
                                   download_callback.get(), state,
                                   download_job.put());
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Starting update downloads", hr));
      return;
    }
    log_event("Update download started.");
    if (!wait_for_download(download_job.get())) {
      download_job->CleanUp();
      return;
    }

    ComPtr<IDownloadResult> download_result;
    hr = downloader->EndDownload(download_job.get(), download_result.put());
    download_job->CleanUp();
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Finishing update downloads", hr));
      return;
    }
    if (cancellation_requested()) {
      set_status(UpdateTaskState::cancelled, "Update download cancelled.");
      log_event("Update download cancelled.");
      return;
    }

    OperationResultCode download_code = orcNotStarted;
    hr = download_result->get_ResultCode(&download_code);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Reading download result", hr));
      return;
    }
    if (download_code == orcFailed) {
      set_status(UpdateTaskState::failed,
                 "One or more updates could not be downloaded.");
      return;
    }
    if (download_code == orcSucceededWithErrors) {
      set_status(UpdateTaskState::failed,
                 "Some updates could not be downloaded; installation was not "
                 "started.");
      return;
    }
    complete_download_progress();
    log_event("All updates downloaded successfully.");

    set_status(UpdateTaskState::installing, "Installing updates...", 0);
    log_event(
        std::format("Starting installation of {} update(s).", update_count));
    ComPtr<IUpdateInstaller> installer;
    hr = session->CreateUpdateInstaller(installer.put());
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Creating update installer", hr));
      return;
    }
    hr = installer->put_Updates(updates.get());
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Preparing update installation", hr));
      return;
    }

    VARIANT install_state;
    VariantInit(&install_state);
    ComPtr<IDispatch> installation_callback;
    installation_callback.attach(new (std::nothrow) AutomationCallback());
    if (!installation_callback) {
      set_status(UpdateTaskState::failed,
                 "Could not create update installation callback.");
      return;
    }
    ComPtr<IInstallationJob> install_job;
    hr = installer->BeginInstall(installation_callback.get(),
                                 installation_callback.get(), install_state,
                                 install_job.put());
    if (FAILED(hr)) {
      const bool blocked_by_reboot =
          hr == static_cast<HRESULT>(0x80240016) ||
          query_system_reboot_pending();
      if (blocked_by_reboot) {
        set_status(UpdateTaskState::completed,
                   "A pending restart is blocking update installation.", 100,
                   true);
        log_event("Installation requires a pending system restart first.");
        return;
      }
      set_status(UpdateTaskState::failed,
                 FormatHresult("Starting update installation", hr));
      return;
    }
    log_event("Update installation started.");
    if (!wait_for_installation(install_job.get())) {
      install_job->CleanUp();
      return;
    }

    ComPtr<IInstallationResult> install_result;
    hr = installer->EndInstall(install_job.get(), install_result.put());
    install_job->CleanUp();
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Finishing update installation", hr));
      return;
    }
    if (cancellation_requested()) {
      set_status(UpdateTaskState::cancelled, "Update installation cancelled.");
      log_event("Update installation cancelled.");
      return;
    }

    OperationResultCode install_code = orcNotStarted;
    hr = install_result->get_ResultCode(&install_code);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Reading installation result", hr));
      return;
    }

    for (LONG idx = 0; idx < update_count; ++idx) {
      ComPtr<IUpdateInstallationResult> item_result;
      if (SUCCEEDED(install_result->GetUpdateResult(idx, item_result.put())) &&
          item_result) {
        OperationResultCode item_code = orcNotStarted;
        if (SUCCEEDED(item_result->get_ResultCode(&item_code))) {
          const UpdateItemResult mapped = map_result_code(item_code);
          if (mapped != UpdateItemResult::pending)
            set_item_install_result(idx, mapped);
          if (mapped == UpdateItemResult::failed) {
            LONG item_hr = 0;
            item_result->get_HResult(&item_hr);
            log_event(std::format(
                "Update #{} failed (HRESULT 0x{:08X}).", idx + 1,
                static_cast<unsigned long>(item_hr)));
          }
        }
      }
    }
    complete_install_progress(map_result_code(install_code));

    VARIANT_BOOL reboot_required = VARIANT_FALSE;
    hr = install_result->get_RebootRequired(&reboot_required);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Checking restart requirement", hr));
      return;
    }
    const bool needs_reboot =
        reboot_required == VARIANT_TRUE ||
        (install_code == orcFailed && query_system_reboot_pending());
    std::string message;
    if (install_code == orcSucceeded) {
      message = "Updates installed successfully.";
    } else if (install_code == orcSucceededWithErrors) {
      message = "Updates installed with some errors.";
    } else if (needs_reboot) {
      message = "A pending restart is blocking update installation.";
    } else {
      message = "Update installation did not succeed.";
    }
    if (needs_reboot && install_code != orcFailed)
      message += " A restart is required.";
    const UpdateTaskState final_state =
        (install_code == orcFailed && !needs_reboot)
            ? UpdateTaskState::failed
            : UpdateTaskState::completed;
    set_status(final_state, message, 100, needs_reboot);
    if (final_state == UpdateTaskState::completed)
      log_event(message);
  }

  mutable std::mutex mutex;
  std::condition_variable condition;
  std::thread worker;
  bool stopping = false;
  bool cancel_requested = false;
  bool fake_mode = false;
  bool fake_resumed = false;
  bool com_initialized = false;
  bool auto_install_after_search = false;
  Command command = Command::none;
  UpdateSnapshot snapshot;
  Counter counter;
  ComPtr<IUpdateSession> session;
  ComPtr<IUpdateCollection> updates;
};

UpdateManager::UpdateManager() : impl(std::make_unique<Impl>()) {}

UpdateManager::~UpdateManager() = default;

void UpdateManager::check_for_updates(bool install_when_found) {
  impl->check_for_updates(install_when_found);
}

void UpdateManager::install_all_updates() { impl->install_all_updates(); }

void UpdateManager::cancel() { impl->cancel(); }

void UpdateManager::set_fake_mode(bool enabled, bool simulate_resumed) {
  impl->set_fake_mode(enabled, simulate_resumed);
}

UpdateSnapshot UpdateManager::snapshot() const { return impl->snapshot_copy(); }

std::string UpdateManager::elapsed() const { return impl->elapsed(); }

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

std::uint64_t DecimalToU64(const DECIMAL &value) {
  ULONG64 converted = 0;
  if (SUCCEEDED(VarUI8FromDec(const_cast<DECIMAL *>(&value), &converted)))
    return static_cast<std::uint64_t>(converted);
  return 0;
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
      snapshot = {UpdateTaskState::searching,
                  "Searching Windows Update for software and driver updates...",
                  0,
                  0,
                  0,
                  false,
                  {},
                  {},
                  {}};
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
      snapshot.total_bytes_downloaded = 0;
      snapshot.total_bytes_total = 0;
      for (auto &item : snapshot.item_progress) {
        if (item.status != UpdateItemStatus::downloaded) {
          item.status = UpdateItemStatus::queued;
          item.percent = 0;
          item.bytes_downloaded = 0;
          item.bytes_total = 0;
        }
      }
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

  void set_progress(std::string message, int progress,
                    std::uint64_t total_downloaded = 0,
                    std::uint64_t total_size = 0) {
    std::lock_guard lock(mutex);
    snapshot.message = std::move(message);
    snapshot.progress = std::clamp(progress, 0, 100);
    if (total_size > 0 || total_downloaded > 0) {
      snapshot.total_bytes_downloaded = total_downloaded;
      snapshot.total_bytes_total = total_size;
    }
  }

  void set_updates(std::vector<std::string> titles,
                   std::vector<UpdateItemProgress> items = {}) {
    std::lock_guard lock(mutex);
    if (items.size() == titles.size())
      snapshot.item_progress = std::move(items);
    else
      snapshot.item_progress.assign(titles.size(), UpdateItemProgress{});
    snapshot.updates = std::move(titles);
  }

  void set_item_progress(std::size_t index, UpdateItemProgress progress) {
    std::lock_guard lock(mutex);
    if (index < snapshot.item_progress.size())
      snapshot.item_progress[index] = progress;
  }

  void set_all_item_progress(std::vector<UpdateItemProgress> items) {
    std::lock_guard lock(mutex);
    if (items.size() == snapshot.updates.size())
      snapshot.item_progress = std::move(items);
  }

  void mark_all_downloaded() {
    std::lock_guard lock(mutex);
    for (auto &item : snapshot.item_progress) {
      item.status = UpdateItemStatus::downloaded;
      item.percent = 100;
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
        snapshot.total_bytes_downloaded = 0;
        snapshot.total_bytes_total = 0;
        for (auto &item : snapshot.item_progress) {
          if (item.status != UpdateItemStatus::downloaded) {
            item.status = UpdateItemStatus::queued;
            item.percent = 0;
          }
        }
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

      try {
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
      } catch (const std::exception &error) {
        const char *description =
            error.what() != nullptr ? error.what() : "(no details)";
        set_status(UpdateTaskState::failed,
                   std::format("Unexpected error during update task: {}",
                               description));
      } catch (...) {
        set_status(UpdateTaskState::failed,
                   "Unexpected unknown error during update task.");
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
    std::vector<UpdateItemProgress> items(
        titles.size(), UpdateItemProgress{UpdateItemStatus::queued, 0, 0, 0});
    set_all_item_progress(items);
    constexpr std::uint64_t kFakeUpdateBytes = 50ULL * 1024ULL * 1024ULL;
    const std::uint64_t total_bytes =
        kFakeUpdateBytes * static_cast<std::uint64_t>(titles.size());

    for (std::size_t index = 0; index < titles.size(); ++index) {
      items[index] = {UpdateItemStatus::initializing, 0, 0, kFakeUpdateBytes};
      set_item_progress(index, items[index]);
      if (!wait_for_fake_step()) {
        set_status(UpdateTaskState::cancelled,
                   "Simulated update download cancelled.");
        log_event("Simulated update download cancelled.");
        return;
      }

      for (int percent = 10; percent <= 100; percent += 10) {
        if (!wait_for_fake_step()) {
          set_status(UpdateTaskState::cancelled,
                     "Simulated update download cancelled.");
          log_event("Simulated update download cancelled.");
          return;
        }
        const std::uint64_t item_done =
            (kFakeUpdateBytes * static_cast<std::uint64_t>(percent)) / 100ULL;
        const std::uint64_t overall_done =
            static_cast<std::uint64_t>(index) * kFakeUpdateBytes + item_done;
        items[index] = {percent == 100 ? UpdateItemStatus::downloaded
                                       : UpdateItemStatus::downloading,
                        percent, item_done, kFakeUpdateBytes};
        set_item_progress(index, items[index]);
        const int overall = static_cast<int>(
            (index * 100 + static_cast<std::size_t>(percent)) / titles.size());
        set_progress("Downloading updates...", overall, overall_done,
                     total_bytes);
      }
    }
    mark_all_downloaded();
    log_event("Simulated updates downloaded successfully.");

    set_status(UpdateTaskState::installing, "Installing updates...", 0);
    log_event(std::format("Starting simulated installation of {} update(s).",
                          titles.size()));
    for (std::size_t index = 0; index < titles.size(); ++index) {
      for (int percent = 20; percent <= 100; percent += 20) {
        if (!wait_for_fake_step()) {
          set_status(UpdateTaskState::cancelled,
                     "Simulated update installation cancelled.");
          log_event("Simulated update installation cancelled.");
          return;
        }
        items[index].status = percent == 100
                                  ? (index == 0 ? UpdateItemStatus::reboot_required
                                                : UpdateItemStatus::installed)
                                  : UpdateItemStatus::installing;
        items[index].percent = percent;
        set_item_progress(index, items[index]);
        const int overall = static_cast<int>(
            (index * 100 + static_cast<std::size_t>(percent)) / titles.size());
        set_progress("Installing updates...", overall);
      }
    }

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
                       std::vector<UpdateItemProgress> &item_progress,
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
      VARIANT_BOOL is_downloaded = VARIANT_FALSE;
      const bool already_downloaded =
          SUCCEEDED(update->get_IsDownloaded(&is_downloaded)) &&
          is_downloaded == VARIANT_TRUE;
      item_progress.push_back(
          {already_downloaded ? UpdateItemStatus::downloaded
                              : UpdateItemStatus::pending,
           already_downloaded ? 100 : 0, 0, 0});
      log_event(std::format("Available update: {}{}", titles.back(),
                            already_downloaded ? " (already downloaded)" : ""));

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
    bool should_retry_on_error = false;
    {
      std::lock_guard lock(mutex);
      should_retry_on_error = auto_install_after_search;
    }

    constexpr int kSearchRetryDelaySeconds = 15;
    const int max_attempts = should_retry_on_error ? 5 : 1;

    for (int attempt = 0; attempt < max_attempts; ++attempt) {
      if (attempt > 0) {
        set_status(UpdateTaskState::searching,
                   "Searching Windows Update for software and driver updates...",
                   0);
      }

      log_event(std::format(
          "Preparing the online update search (attempt {}/{}).", attempt + 1,
          max_attempts));
      updates.reset();
      ComPtr<IUpdateSearcher> searcher;
      HRESULT hr = session->CreateUpdateSearcher(searcher.put());
      if (FAILED(hr)) {
        const std::string err = FormatHresult("Creating update searcher", hr);
        if (attempt + 1 < max_attempts &&
            wait_for_search_retry(kSearchRetryDelaySeconds, err, attempt + 2,
                                  max_attempts)) {
          continue;
        }
        if (cancellation_requested()) {
          set_status(UpdateTaskState::cancelled, "Update search cancelled.");
          log_event("Update search cancelled.");
        } else {
          set_status(UpdateTaskState::failed, err);
        }
        return;
      }

      hr = searcher->put_Online(VARIANT_TRUE);
      if (FAILED(hr)) {
        const std::string err =
            FormatHresult("Enabling online update search", hr);
        if (attempt + 1 < max_attempts &&
            wait_for_search_retry(kSearchRetryDelaySeconds, err, attempt + 2,
                                  max_attempts)) {
          continue;
        }
        if (cancellation_requested()) {
          set_status(UpdateTaskState::cancelled, "Update search cancelled.");
          log_event("Update search cancelled.");
        } else {
          set_status(UpdateTaskState::failed, err);
        }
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
      std::vector<UpdateItemProgress> item_progress;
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
        bool fallback_ok = false;
        if (SUCCEEDED(searcher->get_ServerSelection(&selection)) &&
            selection == ssOthers &&
            SUCCEEDED(searcher->put_ServerSelection(ssWindowsUpdate))) {
          log_event(std::format(
              "{}; retrying with public Windows Update service.",
              error_message));
          error_message.clear();
          fallback_ok = run_search_query(searcher.get(),
                                         L"IsInstalled=0 and IsHidden=0",
                                         primary_results, cancelled,
                                         error_message);
          if (cancelled) {
            set_status(UpdateTaskState::cancelled, error_message);
            return;
          }
        }
        if (!fallback_ok) {
          if (attempt + 1 < max_attempts &&
              wait_for_search_retry(kSearchRetryDelaySeconds, error_message,
                                    attempt + 2, max_attempts)) {
            continue;
          }
          if (cancellation_requested()) {
            set_status(UpdateTaskState::cancelled, "Update search cancelled.");
            log_event("Update search cancelled.");
          } else {
            set_status(UpdateTaskState::failed, error_message);
          }
          return;
        }
      }
      collect_updates(primary_results.get(), combined_updates.get(), seen_keys,
                      titles, item_progress, accepted_eulas);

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
        collect_updates(optional_results.get(), combined_updates.get(),
                        seen_keys, titles, item_progress, accepted_eulas);
      }

      combined_updates->AddRef();
      updates.attach(combined_updates.get());

      const LONG count = static_cast<LONG>(titles.size());
      set_updates(std::move(titles), std::move(item_progress));
      set_accepted_eulas(std::move(accepted_eulas));
      const bool pending_reboot = count == 0 && query_system_reboot_pending();
      finish_search(count, pending_reboot);
      return;
    }
  }

  bool wait_for_download(IDownloadJob *job,
                         const std::vector<LONG> &index_map) {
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
      if (SUCCEEDED(hr) && progress) {
        LONG percent = 0;
        const bool has_percent = SUCCEEDED(progress->get_PercentComplete(&percent));

        DECIMAL total_done_dec{};
        DECIMAL total_all_dec{};
        std::uint64_t total_done = 0;
        std::uint64_t total_all = 0;
        if (SUCCEEDED(progress->get_TotalBytesDownloaded(&total_done_dec)))
          total_done = DecimalToU64(total_done_dec);
        if (SUCCEEDED(progress->get_TotalBytesToDownload(&total_all_dec)))
          total_all = DecimalToU64(total_all_dec);

        LONG overall = has_percent ? std::clamp(percent, 0L, 100L) : 0;
        if (overall == 0 && total_all > 0) {
          overall = static_cast<LONG>(
              std::min<std::uint64_t>(100ULL, (total_done * 100ULL) / total_all));
        }
        if (has_percent || total_all > 0)
          set_progress("Downloading updates...", static_cast<int>(overall),
                       total_done, total_all);

        LONG current_index = -1;
        LONG current_percent = 0;
        DownloadPhase phase = dphDownloading;
        const bool has_current_index =
            SUCCEEDED(progress->get_CurrentUpdateIndex(&current_index));
        const bool has_current_percent =
            SUCCEEDED(progress->get_CurrentUpdatePercentComplete(&current_percent));
        const bool has_phase =
            SUCCEEDED(progress->get_CurrentUpdateDownloadPhase(&phase));

        DECIMAL cur_done_dec{};
        DECIMAL cur_all_dec{};
        std::uint64_t cur_done = 0;
        std::uint64_t cur_all = 0;
        if (SUCCEEDED(progress->get_CurrentUpdateBytesDownloaded(&cur_done_dec)))
          cur_done = DecimalToU64(cur_done_dec);
        if (SUCCEEDED(progress->get_CurrentUpdateBytesToDownload(&cur_all_dec)))
          cur_all = DecimalToU64(cur_all_dec);

        std::vector<UpdateItemProgress> snapshot_items;
        {
          std::lock_guard lock(mutex);
          snapshot_items = snapshot.item_progress;
        }

        for (std::size_t dl_idx = 0; dl_idx < index_map.size(); ++dl_idx) {
          const LONG snap_idx = index_map[dl_idx];
          if (snap_idx < 0 ||
              static_cast<std::size_t>(snap_idx) >= snapshot_items.size()) {
            continue;
          }
          auto &item = snapshot_items[static_cast<std::size_t>(snap_idx)];

          OperationResultCode item_code = orcNotStarted;
          ComPtr<IUpdateDownloadResult> item_res;
          const bool got_res =
              SUCCEEDED(progress->GetUpdateResult(static_cast<LONG>(dl_idx),
                                                  item_res.put())) &&
              item_res && SUCCEEDED(item_res->get_ResultCode(&item_code));

          if (got_res && (item_code == orcSucceeded ||
                          item_code == orcSucceededWithErrors)) {
            item.status = UpdateItemStatus::downloaded;
            item.percent = 100;
            continue;
          }
          if (got_res &&
              (item_code == orcFailed || item_code == orcAborted)) {
            item.status = UpdateItemStatus::failed;
            continue;
          }

          const LONG dl_long = static_cast<LONG>(dl_idx);
          const bool is_current =
              (has_current_index && dl_long == current_index) ||
              (got_res && item_code == orcInProgress);

          if (is_current) {
            int pct = has_current_percent
                          ? static_cast<int>(std::clamp(current_percent, 0L, 100L))
                          : item.percent;
            if (pct == 0 && cur_all > 0) {
              pct = static_cast<int>(
                  std::min<std::uint64_t>(100ULL, (cur_done * 100ULL) / cur_all));
            }
            if (has_phase && phase == dphInitializing && cur_done == 0 && pct == 0) {
              item.status = UpdateItemStatus::initializing;
            } else if (has_phase && phase == dphVerifying) {
              item.status = UpdateItemStatus::verifying;
            } else {
              item.status = UpdateItemStatus::downloading;
            }
            item.percent = pct;
            item.bytes_downloaded = cur_done;
            item.bytes_total = cur_all;
          } else if (has_current_index && dl_long < current_index && !got_res) {
            item.status = UpdateItemStatus::downloaded;
            item.percent = 100;
          } else {
            item.status = UpdateItemStatus::queued;
            item.percent = 0;
          }
        }
        set_all_item_progress(std::move(snapshot_items));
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

  bool wait_for_search_retry(int delay_seconds, const std::string &reason,
                             int next_attempt, int total_attempts) {
    log_event(std::format(
        "{}; waiting {} seconds before retrying search ({}/{})...", reason,
        delay_seconds, next_attempt, total_attempts));
    for (int remaining = delay_seconds; remaining > 0; --remaining) {
      set_progress(std::format(
                       "Update check failed; retrying in {}s (attempt {}/{})...",
                       remaining, next_attempt, total_attempts),
                   0);
      std::unique_lock lock(mutex);
      condition.wait_for(lock, std::chrono::seconds(1),
                         [this] { return stopping || cancel_requested; });
      if (stopping || cancel_requested)
        return false;
    }
    return true;
  }

  bool wait_for_retry_delay(int delay_seconds, std::size_t retry_count,
                            int next_attempt, int total_attempts) {
    for (int remaining = delay_seconds; remaining > 0; --remaining) {
      set_progress(std::format(
                       "Waiting {}s to retry {} update{} (attempt {}/{})...",
                       remaining, retry_count, retry_count == 1 ? "" : "s",
                       next_attempt, total_attempts),
                   0);
      std::unique_lock lock(mutex);
      condition.wait_for(lock, std::chrono::seconds(1),
                         [this] { return stopping || cancel_requested; });
      if (stopping || cancel_requested)
        return false;
    }
    return true;
  }

  bool wait_for_installation(IInstallationJob *job,
                             const std::vector<LONG> &index_map) {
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
      if (SUCCEEDED(hr) && progress) {
        LONG percent = 0;
        if (SUCCEEDED(progress->get_PercentComplete(&percent))) {
          set_progress("Installing updates...", percent);
        }

        LONG current_index = -1;
        LONG current_percent = 0;
        const bool has_current_index =
            SUCCEEDED(progress->get_CurrentUpdateIndex(&current_index));
        const bool has_current_percent = SUCCEEDED(
            progress->get_CurrentUpdatePercentComplete(&current_percent));

        std::vector<UpdateItemProgress> snapshot_items;
        {
          std::lock_guard lock(mutex);
          snapshot_items = snapshot.item_progress;
        }

        for (std::size_t inst_idx = 0; inst_idx < index_map.size();
             ++inst_idx) {
          const LONG snap_idx = index_map[inst_idx];
          if (snap_idx < 0 ||
              static_cast<std::size_t>(snap_idx) >= snapshot_items.size()) {
            continue;
          }
          auto &item = snapshot_items[static_cast<std::size_t>(snap_idx)];
          if (item.status == UpdateItemStatus::installed ||
              item.status == UpdateItemStatus::reboot_required) {
            continue;
          }

          const LONG inst_long = static_cast<LONG>(inst_idx);
          OperationResultCode item_code = orcNotStarted;
          ComPtr<IUpdateInstallationResult> item_res;
          const bool got_res =
              SUCCEEDED(progress->GetUpdateResult(inst_long, item_res.put())) &&
              item_res && SUCCEEDED(item_res->get_ResultCode(&item_code));

          if (got_res && (item_code == orcSucceeded ||
                          item_code == orcSucceededWithErrors)) {
            VARIANT_BOOL item_reboot = VARIANT_FALSE;
            const bool needs_reboot =
                SUCCEEDED(item_res->get_RebootRequired(&item_reboot)) &&
                item_reboot == VARIANT_TRUE;
            item.status = needs_reboot ? UpdateItemStatus::reboot_required
                                       : UpdateItemStatus::installed;
            item.percent = 100;
          } else if (got_res &&
                     (item_code == orcFailed || item_code == orcAborted)) {
            item.status = UpdateItemStatus::failed;
          } else if ((has_current_index && inst_long == current_index) ||
                     (got_res && item_code == orcInProgress)) {
            item.status = UpdateItemStatus::installing;
            if (has_current_percent)
              item.percent =
                  static_cast<int>(std::clamp(current_percent, 0L, 100L));
          } else if (has_current_index && inst_long < current_index && !got_res) {
            item.status = UpdateItemStatus::installed;
            item.percent = 100;
          } else {
            item.status = UpdateItemStatus::downloaded;
            item.percent = 100;
          }
        }
        set_all_item_progress(std::move(snapshot_items));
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

    CLSID coll_clsid{};
    hr = CLSIDFromProgID(L"Microsoft.Update.UpdateColl", &coll_clsid);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Locating update collection", hr));
      return;
    }
    constexpr int kDownloadRetryDelaySeconds = 20;
    constexpr int kMaxDownloadRetries = 2;

    for (int dl_attempt = 0; dl_attempt <= kMaxDownloadRetries; ++dl_attempt) {
      ComPtr<IUpdateCollection> download_updates;
      hr = CoCreateInstance(coll_clsid, nullptr, CLSCTX_INPROC_SERVER,
                            __uuidof(IUpdateCollection),
                            reinterpret_cast<void **>(download_updates.put()));
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Creating download update collection", hr));
        return;
      }

      std::vector<LONG> download_index_map;
      std::vector<UpdateItemProgress> initial_items(
          static_cast<std::size_t>(update_count));
      for (LONG index = 0; index < update_count; ++index) {
        ComPtr<IUpdate> update;
        hr = updates->get_Item(index, update.put());
        if (FAILED(hr) || !update)
          continue;

        VARIANT_BOOL is_downloaded = VARIANT_FALSE;
        const bool already_downloaded =
            SUCCEEDED(update->get_IsDownloaded(&is_downloaded)) &&
            is_downloaded == VARIANT_TRUE;
        if (already_downloaded) {
          initial_items[static_cast<std::size_t>(index)] = {
              UpdateItemStatus::downloaded, 100, 0, 0};
          continue;
        }

        LONG added_idx = 0;
        hr = download_updates->Add(update.get(), &added_idx);
        if (FAILED(hr)) {
          set_status(UpdateTaskState::failed,
                     FormatHresult("Queueing update for download", hr));
          return;
        }
        download_index_map.push_back(index);
        initial_items[static_cast<std::size_t>(index)] = {
            UpdateItemStatus::queued, 0, 0, 0};
      }
      set_all_item_progress(std::move(initial_items));

      if (download_index_map.empty()) {
        log_event("All updates are already downloaded in the local cache.");
        mark_all_downloaded();
        break;
      }

      set_status(UpdateTaskState::downloading, "Downloading updates...", 0);

      ComPtr<IUpdateDownloader> downloader;
      hr = session->CreateUpdateDownloader(downloader.put());
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Creating update downloader", hr));
        return;
      }
      hr = downloader->put_Updates(download_updates.get());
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
      log_event(std::format(
          "Starting download of {} update(s) ({} cached, attempt {}/{}).",
          download_index_map.size(),
          static_cast<std::size_t>(update_count) - download_index_map.size(),
          dl_attempt + 1, kMaxDownloadRetries + 1));
      hr = downloader->BeginDownload(download_callback.get(),
                                     download_callback.get(), state,
                                     download_job.put());
      if (FAILED(hr)) {
        const std::string err = FormatHresult("Starting update downloads", hr);
        if (dl_attempt < kMaxDownloadRetries &&
            wait_for_retry_delay(kDownloadRetryDelaySeconds,
                                 download_index_map.size(), dl_attempt + 2,
                                 kMaxDownloadRetries + 1)) {
          continue;
        }
        if (cancellation_requested()) {
          set_status(UpdateTaskState::cancelled, "Update download cancelled.");
          log_event("Update download cancelled.");
        } else {
          set_status(UpdateTaskState::failed, err);
        }
        return;
      }
      log_event("Update download started.");
      if (!wait_for_download(download_job.get(), download_index_map)) {
        download_job->CleanUp();
        return;
      }

      ComPtr<IDownloadResult> download_result;
      hr = downloader->EndDownload(download_job.get(), download_result.put());
      download_job->CleanUp();
      if (FAILED(hr)) {
        const std::string err = FormatHresult("Finishing update downloads", hr);
        if (dl_attempt < kMaxDownloadRetries && !cancellation_requested() &&
            wait_for_retry_delay(kDownloadRetryDelaySeconds,
                                 download_index_map.size(), dl_attempt + 2,
                                 kMaxDownloadRetries + 1)) {
          continue;
        }
        set_status(UpdateTaskState::failed, err);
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

      std::size_t dl_failed_count = 0;
      {
        std::vector<UpdateItemProgress> final_dl_items;
        std::vector<std::string> titles_copy;
        {
          std::lock_guard lock(mutex);
          final_dl_items = snapshot.item_progress;
          titles_copy = snapshot.updates;
        }
        for (std::size_t dl_idx = 0; dl_idx < download_index_map.size();
             ++dl_idx) {
          const LONG snap_idx = download_index_map[dl_idx];
          if (snap_idx < 0 ||
              static_cast<std::size_t>(snap_idx) >= final_dl_items.size()) {
            continue;
          }
          auto &item = final_dl_items[static_cast<std::size_t>(snap_idx)];
          ComPtr<IUpdateDownloadResult> item_res;
          OperationResultCode item_code = orcNotStarted;
          LONG item_hr = 0;
          if (SUCCEEDED(download_result->GetUpdateResult(
                  static_cast<LONG>(dl_idx), item_res.put())) &&
              item_res && SUCCEEDED(item_res->get_ResultCode(&item_code))) {
            item_res->get_HResult(&item_hr);
            if (item_code == orcSucceeded ||
                item_code == orcSucceededWithErrors) {
              item.status = UpdateItemStatus::downloaded;
              item.percent = 100;
            } else {
              item.status = UpdateItemStatus::failed;
              ++dl_failed_count;
              const std::string &title =
                  static_cast<std::size_t>(snap_idx) < titles_copy.size()
                      ? titles_copy[static_cast<std::size_t>(snap_idx)]
                      : "Unknown update";
              log_event(std::format(
                  "Download failed for '{}' (code {}, HRESULT 0x{:08X}).",
                  title, static_cast<int>(item_code),
                  static_cast<unsigned long>(item_hr)));
            }
          }
        }
        set_all_item_progress(std::move(final_dl_items));
      }

      if (download_code == orcFailed ||
          download_code == orcSucceededWithErrors) {
        if (dl_attempt < kMaxDownloadRetries &&
            wait_for_retry_delay(
                kDownloadRetryDelaySeconds,
                dl_failed_count > 0 ? dl_failed_count
                                    : download_index_map.size(),
                dl_attempt + 2, kMaxDownloadRetries + 1)) {
          continue;
        }
        set_status(UpdateTaskState::failed,
                   download_code == orcFailed
                       ? "One or more updates could not be downloaded."
                       : "Some updates could not be downloaded; installation "
                         "was not started.");
        return;
      }
      mark_all_downloaded();
      log_event("All updates downloaded successfully.");
      break;
    }

    constexpr int kInstallRetryDelaySeconds = 20;
    constexpr int kMaxInstallRetries = 2;

    ComPtr<IUpdateCollection> install_updates;
    install_updates.attach(updates.get());
    updates->AddRef();

    std::vector<LONG> install_index_map;
    install_index_map.reserve(static_cast<std::size_t>(update_count));
    for (LONG index = 0; index < update_count; ++index)
      install_index_map.push_back(index);

    bool any_reboot_required = false;
    OperationResultCode last_install_code = orcNotStarted;

    for (int attempt = 0; attempt <= kMaxInstallRetries; ++attempt) {
      if (attempt > 0) {
        std::vector<UpdateItemProgress> retry_items;
        {
          std::lock_guard lock(mutex);
          retry_items = snapshot.item_progress;
        }
        for (LONG snap_idx : install_index_map) {
          if (snap_idx >= 0 &&
              static_cast<std::size_t>(snap_idx) < retry_items.size()) {
            retry_items[static_cast<std::size_t>(snap_idx)].status =
                UpdateItemStatus::downloaded;
            retry_items[static_cast<std::size_t>(snap_idx)].percent = 100;
          }
        }
        set_all_item_progress(std::move(retry_items));
      }

      set_status(UpdateTaskState::installing, "Installing updates...", 0);
      log_event(std::format(
          "Starting installation of {} update(s) (attempt {}/{}).",
          install_index_map.size(), attempt + 1, kMaxInstallRetries + 1));

      ComPtr<IUpdateInstaller> installer;
      hr = session->CreateUpdateInstaller(installer.put());
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Creating update installer", hr));
        return;
      }
      hr = installer->put_Updates(install_updates.get());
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
        const bool reboot_pending = query_system_reboot_pending();
        if (reboot_pending) {
          set_status(UpdateTaskState::completed,
                     "A pending restart is blocking update installation.", 100,
                     true);
          log_event("Installation requires a pending system restart first.");
          return;
        }
        if (attempt < kMaxInstallRetries) {
          log_event(std::format(
              "{}; waiting {} seconds before retrying...",
              FormatHresult("Starting update installation", hr),
              kInstallRetryDelaySeconds));
          if (!wait_for_retry_delay(kInstallRetryDelaySeconds,
                                    install_index_map.size(), attempt + 2,
                                    kMaxInstallRetries + 1)) {
            set_status(UpdateTaskState::cancelled,
                       "Update installation cancelled.");
            log_event("Update installation cancelled during retry wait.");
            return;
          }
          continue;
        }
        if (hr == static_cast<HRESULT>(0x80240016)) {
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
      if (!wait_for_installation(install_job.get(), install_index_map)) {
        install_job->CleanUp();
        return;
      }

      ComPtr<IInstallationResult> install_result;
      hr = installer->EndInstall(install_job.get(), install_result.put());
      install_job->CleanUp();
      if (FAILED(hr)) {
        if (attempt < kMaxInstallRetries && !cancellation_requested() &&
            !query_system_reboot_pending()) {
          log_event(std::format(
              "{}; waiting {} seconds before retrying...",
              FormatHresult("Finishing update installation", hr),
              kInstallRetryDelaySeconds));
          if (!wait_for_retry_delay(kInstallRetryDelaySeconds,
                                    install_index_map.size(), attempt + 2,
                                    kMaxInstallRetries + 1)) {
            set_status(UpdateTaskState::cancelled,
                       "Update installation cancelled.");
            log_event("Update installation cancelled during retry wait.");
            return;
          }
          continue;
        }
        set_status(UpdateTaskState::failed,
                   FormatHresult("Finishing update installation", hr));
        return;
      }
      if (cancellation_requested()) {
        set_status(UpdateTaskState::cancelled, "Update installation cancelled.");
        log_event("Update installation cancelled.");
        return;
      }

      hr = install_result->get_ResultCode(&last_install_code);
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Reading installation result", hr));
        return;
      }

      VARIANT_BOOL reboot_required = VARIANT_FALSE;
      hr = install_result->get_RebootRequired(&reboot_required);
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Checking restart requirement", hr));
        return;
      }
      if (reboot_required == VARIANT_TRUE)
        any_reboot_required = true;

      std::vector<LONG> failed_indices;
      {
        std::vector<UpdateItemProgress> final_install_items;
        std::vector<std::string> titles_copy;
        {
          std::lock_guard lock(mutex);
          final_install_items = snapshot.item_progress;
          titles_copy = snapshot.updates;
        }
        for (std::size_t inst_idx = 0; inst_idx < install_index_map.size();
             ++inst_idx) {
          const LONG snap_idx = install_index_map[inst_idx];
          if (snap_idx < 0 ||
              static_cast<std::size_t>(snap_idx) >= final_install_items.size()) {
            continue;
          }
          auto &item = final_install_items[static_cast<std::size_t>(snap_idx)];
          ComPtr<IUpdateInstallationResult> item_res;
          OperationResultCode item_code = orcNotStarted;
          LONG item_hr = 0;
          VARIANT_BOOL item_reboot = VARIANT_FALSE;
          if (SUCCEEDED(install_result->GetUpdateResult(
                  static_cast<LONG>(inst_idx), item_res.put())) &&
              item_res && SUCCEEDED(item_res->get_ResultCode(&item_code))) {
            item_res->get_HResult(&item_hr);
            const bool item_needs_reboot =
                SUCCEEDED(item_res->get_RebootRequired(&item_reboot)) &&
                item_reboot == VARIANT_TRUE;
            if (item_needs_reboot)
              any_reboot_required = true;
            if (item_code == orcSucceeded ||
                item_code == orcSucceededWithErrors) {
              item.status = item_needs_reboot ? UpdateItemStatus::reboot_required
                                              : UpdateItemStatus::installed;
              item.percent = 100;
            } else {
              item.status = UpdateItemStatus::failed;
              failed_indices.push_back(snap_idx);
              const std::string &title =
                  static_cast<std::size_t>(snap_idx) < titles_copy.size()
                      ? titles_copy[static_cast<std::size_t>(snap_idx)]
                      : "Unknown update";
              log_event(std::format(
                  "Installation failed for '{}' (code {}, HRESULT 0x{:08X}).",
                  title, static_cast<int>(item_code),
                  static_cast<unsigned long>(item_hr)));
            }
          }
        }
        set_all_item_progress(std::move(final_install_items));
      }

      if (failed_indices.empty() || attempt >= kMaxInstallRetries ||
          query_system_reboot_pending()) {
        break;
      }

      ComPtr<IUpdateCollection> retry_collection;
      hr = CoCreateInstance(coll_clsid, nullptr, CLSCTX_INPROC_SERVER,
                            __uuidof(IUpdateCollection),
                            reinterpret_cast<void **>(retry_collection.put()));
      if (FAILED(hr) || !retry_collection)
        break;

      std::vector<LONG> next_index_map;
      for (LONG snap_idx : failed_indices) {
        ComPtr<IUpdate> failed_update;
        if (SUCCEEDED(updates->get_Item(snap_idx, failed_update.put())) &&
            failed_update) {
          LONG added_idx = 0;
          if (SUCCEEDED(retry_collection->Add(failed_update.get(), &added_idx)))
            next_index_map.push_back(snap_idx);
        }
      }
      if (next_index_map.empty())
        break;

      log_event(std::format(
          "{} update(s) failed to install; waiting {} seconds before retry "
          "({}/{})...",
          next_index_map.size(), kInstallRetryDelaySeconds, attempt + 2,
          kMaxInstallRetries + 1));
      if (!wait_for_retry_delay(kInstallRetryDelaySeconds,
                                next_index_map.size(), attempt + 2,
                                kMaxInstallRetries + 1)) {
        set_status(UpdateTaskState::cancelled, "Update installation cancelled.");
        log_event("Update installation cancelled during retry wait.");
        return;
      }

      install_updates.reset();
      install_updates.attach(retry_collection.get());
      retry_collection->AddRef();
      install_index_map = std::move(next_index_map);
    }

    std::size_t installed_count = 0;
    std::size_t failed_count = 0;
    {
      std::lock_guard lock(mutex);
      for (const auto &item : snapshot.item_progress) {
        if (item.status == UpdateItemStatus::installed ||
            item.status == UpdateItemStatus::reboot_required) {
          ++installed_count;
        } else if (item.status == UpdateItemStatus::failed) {
          ++failed_count;
        }
      }
    }

    const bool needs_reboot =
        any_reboot_required ||
        (failed_count > 0 && query_system_reboot_pending());
    std::string message;
    UpdateTaskState final_state = UpdateTaskState::completed;
    if (failed_count == 0 && last_install_code != orcFailed) {
      message = "Updates installed successfully.";
    } else if (installed_count > 0) {
      message = std::format(
          "Installed {} update(s); {} update(s) could not be installed.",
          installed_count, failed_count);
    } else if (needs_reboot) {
      message = "A pending restart is blocking update installation.";
    } else {
      message = "Update installation did not succeed.";
      final_state = UpdateTaskState::failed;
    }
    if (needs_reboot && final_state == UpdateTaskState::completed &&
        installed_count > 0) {
      message += " A restart is required.";
    }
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

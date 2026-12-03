#include <windows.h>
#include <wuapi.h>

#include <condition_variable>
#include <format>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>

#include <oleauto.h>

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

  void check_for_updates() {
    std::lock_guard lock(mutex);
    if (is_busy(snapshot.operation))
      return;
    command = Command::check;
    cancel_requested = false;
    snapshot = {UpdateTaskState::searching,
                "Searching Windows Update for software and driver updates...",
                0,
                {}};
    condition.notify_one();
  }

  void install_all_updates() {
    std::lock_guard lock(mutex);
    if (snapshot.operation != UpdateTaskState::ready ||
        snapshot.updates.empty())
      return;
    command = Command::install;
    cancel_requested = false;
    snapshot.operation = UpdateTaskState::downloading;
    snapshot.message = "Downloading updates...";
    snapshot.progress = 0;
    condition.notify_one();
  }

  void cancel() {
    std::lock_guard lock(mutex);
    if (is_busy(snapshot.operation)) {
      cancel_requested = true;
      snapshot.message = "Cancellation requested...";
    }
  }

  UpdateSnapshot snapshot_copy() const {
    std::lock_guard lock(mutex);
    return snapshot;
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

  void set_status(UpdateTaskState operation, std::string message,
                  int progress = 0) {
    const std::string log_message = message;
    {
      std::lock_guard lock(mutex);
      snapshot.operation = operation;
      snapshot.message = std::move(message);
      snapshot.progress = progress;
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
    snapshot.updates = std::move(titles);
  }

  bool initialize_com() {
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
      {
        std::unique_lock lock(mutex);
        condition.wait(lock,
                       [this] { return stopping || command != Command::none; });
        if (stopping)
          break;
        next = command;
        command = Command::none;
      }

      if (!session && !initialize_com())
        continue;

      if (next == Command::check) {
        search_updates();
      } else if (next == Command::install) {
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

  void search_updates() {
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

    BSTR criteria = SysAllocString(L"IsInstalled=0 and IsHidden=0");
    if (criteria == nullptr) {
      set_status(UpdateTaskState::failed,
                 "Could not allocate Windows Update search criteria.");
      return;
    }

    VARIANT state;
    VariantInit(&state);
    ComPtr<IDispatch> callback;
    callback.attach(new (std::nothrow) AutomationCallback());
    if (!callback) {
      SysFreeString(criteria);
      set_status(UpdateTaskState::failed,
                 "Could not create update search callback.");
      return;
    }
    ComPtr<ISearchJob> job;
    hr = searcher->BeginSearch(criteria, callback.get(), state, job.put());
    SysFreeString(criteria);
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Starting update search", hr));
      return;
    }

    bool abort_requested = false;
    while (true) {
      VARIANT_BOOL completed = VARIANT_FALSE;
      hr = job->get_IsCompleted(&completed);
      if (FAILED(hr)) {
        job->RequestAbort();
        set_status(UpdateTaskState::failed,
                   FormatHresult("Checking search progress", hr));
        return;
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
      ComPtr<ISearchResult> cancelled_result;
      const HRESULT end_result =
          searcher->EndSearch(job.get(), cancelled_result.put());
      job->CleanUp();
      const std::string message =
          FAILED(end_result)
              ? "Update search cancelled. " +
                    FormatHresult("Finishing cancelled search", end_result)
              : "Update search cancelled.";
      set_status(UpdateTaskState::cancelled, message);
      return;
    }

    ComPtr<ISearchResult> result;
    hr = searcher->EndSearch(job.get(), result.put());
    job->CleanUp();
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Finishing update search", hr));
      return;
    }

    hr = result->get_Updates(updates.put());
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Reading search results", hr));
      return;
    }

    LONG count = 0;
    hr = updates->get_Count(&count);
    if (FAILED(hr)) {
      updates.reset();
      set_status(UpdateTaskState::failed,
                 FormatHresult("Counting available updates", hr));
      return;
    }

    std::vector<std::string> titles;
    titles.reserve(static_cast<std::size_t>(count));
    for (LONG index = 0; index < count; ++index) {
      ComPtr<IUpdate> update;
      hr = updates->get_Item(index, update.put());
      if (FAILED(hr)) {
        application_log.append(FormatHresult("Reading update details", hr) +
                               "\n");
        titles.push_back("Update details unavailable");
        continue;
      }

      BSTR title = nullptr;
      hr = update->get_Title(&title);
      if (FAILED(hr)) {
        application_log.append(FormatHresult("Reading update title", hr) +
                               "\n");
        titles.push_back("Update title unavailable");
      } else {
        titles.push_back(BstrToUtf8(title));
        SysFreeString(title);
      }
    }

    set_updates(std::move(titles));
    if (count == 0) {
      set_status(UpdateTaskState::completed,
                 "No available updates were found.");
      application_log.append("[Updates] No available updates were found\n");
    } else {
      set_status(UpdateTaskState::ready,
                 std::format("Found {} available update(s).", count));
      application_log.append(
          std::format("[Updates] Found {} available update(s)\n", count));
    }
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
      }

      if (completed == VARIANT_TRUE)
        return true;
      if (cancellation_requested() && !abort_requested) {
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
      }

      if (completed == VARIANT_TRUE)
        return true;
      if (cancellation_requested() && !abort_requested) {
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

    std::vector<std::string> unaccepted_eulas;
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
      if (eula_accepted == VARIANT_TRUE)
        continue;

      BSTR title = nullptr;
      hr = update->get_Title(&title);
      if (FAILED(hr)) {
        set_status(UpdateTaskState::failed,
                   FormatHresult("Reading update title", hr));
        return;
      }
      unaccepted_eulas.push_back(BstrToUtf8(title));
      SysFreeString(title);
    }
    if (!unaccepted_eulas.empty()) {
      std::string message = "Some updates require license agreement acceptance "
                            "in Windows Update. "
                            "They were not accepted automatically: ";
      for (std::size_t index = 0; index < unaccepted_eulas.size(); ++index) {
        if (index != 0)
          message += "; ";
        message += unaccepted_eulas[index];
      }
      set_status(UpdateTaskState::failed, std::move(message));
      return;
    }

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
    hr = downloader->BeginDownload(download_callback.get(),
                                   download_callback.get(), state,
                                   download_job.put());
    if (FAILED(hr)) {
      set_status(UpdateTaskState::failed,
                 FormatHresult("Starting update downloads", hr));
      return;
    }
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

    set_status(UpdateTaskState::installing, "Installing updates...", 0);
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
      set_status(UpdateTaskState::failed,
                 FormatHresult("Starting update installation", hr));
      return;
    }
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
      return;
    }

    OperationResultCode install_code = orcNotStarted;
    hr = install_result->get_ResultCode(&install_code);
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
    std::string message;
    if (install_code == orcSucceeded) {
      message = "Updates installed successfully.";
    } else if (install_code == orcSucceededWithErrors) {
      message = "Updates installed with some errors.";
    } else {
      message = "Update installation did not succeed.";
    }
    if (reboot_required == VARIANT_TRUE)
      message += " A restart is required.";
    set_status(install_code == orcFailed ? UpdateTaskState::failed
                                         : UpdateTaskState::completed,
               message, 100);
    application_log.append("[Updates] " + message + "\n");
  }

  mutable std::mutex mutex;
  std::condition_variable condition;
  std::thread worker;
  bool stopping = false;
  bool cancel_requested = false;
  bool com_initialized = false;
  Command command = Command::none;
  UpdateSnapshot snapshot;
  ComPtr<IUpdateSession> session;
  ComPtr<IUpdateCollection> updates;
};

UpdateManager::UpdateManager() : impl(std::make_unique<Impl>()) {}

UpdateManager::~UpdateManager() = default;

void UpdateManager::check_for_updates() { impl->check_for_updates(); }

void UpdateManager::install_all_updates() { impl->install_all_updates(); }

void UpdateManager::cancel() { impl->cancel(); }

UpdateSnapshot UpdateManager::snapshot() const { return impl->snapshot_copy(); }

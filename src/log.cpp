#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <sstream>

#include <windows.h>

#include "log.h"

namespace {

std::string ResolveLogFilePath() {
    wchar_t program_data[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"ProgramData", program_data, MAX_PATH);
    std::filesystem::path dir =
        (len > 0 && len < MAX_PATH) ? std::filesystem::path(program_data)
                                    : std::filesystem::temp_directory_path();
    dir /= "DriverInstaller";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / "app.log").string();
}

std::string CurrentTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_now{};
    localtime_s(&tm_now, &tt);
    return std::format("{:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}",
                       tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                       tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
}

} // namespace

class Log::Impl {
  public:
    Impl() : log_path(ResolveLogFilePath()) {
        const int wide_len = MultiByteToWideChar(
            CP_UTF8, 0, log_path.data(), static_cast<int>(log_path.size()), nullptr, 0);
        if (wide_len > 0) {
            wide_log_path.resize(static_cast<std::size_t>(wide_len));
            MultiByteToWideChar(CP_UTF8, 0, log_path.data(),
                                static_cast<int>(log_path.size()),
                                wide_log_path.data(), wide_len);
        }
        std::ofstream file(log_path, std::ios::app);
        if (file)
            file << "\n[" << CurrentTimestamp() << "] === Session started ===\n";
    }

    mutable std::mutex mutex;
    std::ostringstream stream;
    std::string log_path;
    std::wstring wide_log_path;
    HANDLE console_output = INVALID_HANDLE_VALUE;
};

Log::Log() : impl(std::make_unique<Impl>()) {}

Log::~Log() = default;

std::string Log::str() const {
    std::lock_guard<std::mutex> lock(impl->mutex);
    return impl->stream.str();
}

std::string Log::file_path() const {
    std::lock_guard<std::mutex> lock(impl->mutex);
    return impl->log_path;
}

void Log::append(const std::string &message) {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->stream << message;
    if (!impl->log_path.empty()) {
        std::ofstream file(impl->log_path, std::ios::app);
        if (file)
            file << "[" << CurrentTimestamp() << "] " << message;
    }
    if (impl->console_output != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteConsoleA(impl->console_output, message.data(),
                      static_cast<DWORD>(message.size()), &written, nullptr);
    }
}

void Log::write_crash_log(const char *message) noexcept {
    if (message == nullptr || *message == '\0' || impl->wide_log_path.empty())
        return;

    HANDLE file = CreateFileW(impl->wide_log_path.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;

    constexpr char prefix[] = "[CRASH] ";
    DWORD written = 0;
    WriteFile(file, prefix, sizeof(prefix) - 1, &written, nullptr);
    WriteFile(file, message, static_cast<DWORD>(std::strlen(message)), &written, nullptr);
    CloseHandle(file);
}

void Log::clear() {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->stream.str("");
    impl->stream.clear();
}

bool Log::enable_console_output() {
    std::lock_guard<std::mutex> lock(impl->mutex);
    if (impl->console_output != INVALID_HANDLE_VALUE)
        return true;

    if (GetConsoleWindow() == nullptr &&
        !AttachConsole(ATTACH_PARENT_PROCESS) && !AllocConsole())
        return false;

    if (!SetConsoleOutputCP(CP_UTF8) || !SetConsoleCP(CP_UTF8))
        return false;
    impl->console_output =
        CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                    nullptr);
    HANDLE console_input =
        CreateFileW(L"CONIN$", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, 0, nullptr);
    if (impl->console_output == INVALID_HANDLE_VALUE ||
        console_input == INVALID_HANDLE_VALUE) {
        if (impl->console_output != INVALID_HANDLE_VALUE) {
            CloseHandle(impl->console_output);
            impl->console_output = INVALID_HANDLE_VALUE;
        }
        if (console_input != INVALID_HANDLE_VALUE)
            CloseHandle(console_input);
        return false;
    }

    if (!SetStdHandle(STD_OUTPUT_HANDLE, impl->console_output) ||
        !SetStdHandle(STD_ERROR_HANDLE, impl->console_output) ||
        !SetStdHandle(STD_INPUT_HANDLE, console_input))
        return false;
    return std::freopen("CONOUT$", "w", stdout) != nullptr &&
           std::freopen("CONOUT$", "w", stderr) != nullptr &&
           std::freopen("CONIN$", "r", stdin) != nullptr;
}

Log application_log;

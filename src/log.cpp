#include <mutex>
#include <sstream>

#include <windows.h>

#include "log.h"

class Log::Impl {
  public:
    mutable std::mutex mutex;
    std::ostringstream stream;
    HANDLE console_output = INVALID_HANDLE_VALUE;
};

Log::Log() : impl(std::make_unique<Impl>()) {}

Log::~Log() = default;

std::string Log::str() const {
    std::lock_guard<std::mutex> lock(impl->mutex);
    return impl->stream.str();
}

void Log::append(const std::string &message) {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->stream << message;
    if (impl->console_output != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteConsoleA(impl->console_output, message.data(),
                      static_cast<DWORD>(message.size()), &written, nullptr);
    }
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

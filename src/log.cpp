#include <mutex>
#include <sstream>

#include "log.h"

class Log::Impl {
  public:
    mutable std::mutex mutex;
    std::ostringstream stream;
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
}

void Log::clear() {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->stream.str("");
    impl->stream.clear();
}

Log application_log;

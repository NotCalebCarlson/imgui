#include <sstream>

#include "counter.h"

void Counter::start_counter() { start_time = std::chrono::steady_clock::now(); }

std::string Counter::update() const {
    const auto current_time = std::chrono::steady_clock::now();
    const auto diff_seconds =
        std::chrono::duration_cast<std::chrono::seconds>(current_time - start_time);

    std::ostringstream stream;
    stream << diff_seconds;
    return stream.str();
}

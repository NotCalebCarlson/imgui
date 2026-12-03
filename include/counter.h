#pragma once

#include <chrono>
#include <string>

class Counter {
  private:
    std::chrono::steady_clock::time_point start_time;

  public:
    Counter() = default;

    void start_counter();
    std::string update() const;
};

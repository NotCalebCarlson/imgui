#pragma once

#include <chrono>
#include <iostream>
#include <sstream>
#include <string>

using namespace std::chrono;

class Counter {
private:

    time_point<steady_clock> start_time;

public:

    Counter() {};
    ~Counter() {};

    void start_counter() {
        this->start_time = steady_clock::now();
    }

    std::string update() {
        auto current_time = steady_clock::now();
        auto diff_seconds = duration_cast<seconds>(current_time - this->start_time);

        std::ostringstream oss;
        oss << diff_seconds;

        return oss.str();
    }
};








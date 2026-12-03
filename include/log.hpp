#pragma once
#include <mutex>
#include <string>
#include <sstream>

using namespace std;

class Log {
private:
    mutex mtx;
    ostringstream log;

public:
    Log() : log("") {};
    ~Log() {};

    string str() {
        lock_guard<mutex> lock(this->mtx);
        return this->log.str();
    }

    void append(string str) {
        lock_guard<mutex> lock(this->mtx);
        this->log << str;
    }

    void clear() {
        lock_guard<mutex> lock(this->mtx);
        this->log.str("");
        this->log.clear();
    }
};

extern Log application_log;
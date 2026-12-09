#pragma once

#include <memory>
#include <string>

class Log {
  private:
    class Impl;
    std::unique_ptr<Impl> impl;

  public:
    Log();
    ~Log();

    Log(const Log &) = delete;
    Log &operator=(const Log &) = delete;

    std::string str() const;
    std::string file_path() const;
    void append(const std::string &message);
    void write_crash_log(const char *message) noexcept;
    void clear();
    bool enable_console_output();
};

extern Log application_log;
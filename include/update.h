#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

enum class UpdateTaskState {
  idle,
  searching,
  ready,
  downloading,
  installing,
  completed,
  cancelled,
  failed,
};

enum class UpdateItemStatus {
  pending,
  queued,
  initializing,
  downloading,
  verifying,
  downloaded,
  installing,
  installed,
  reboot_required,
  failed,
};

struct UpdateItemProgress {
  UpdateItemStatus status = UpdateItemStatus::pending;
  int percent = 0;
  std::uint64_t bytes_downloaded = 0;
  std::uint64_t bytes_total = 0;
};

struct UpdateSnapshot {
  UpdateTaskState operation = UpdateTaskState::idle;
  std::string message;
  int progress = 0;
  std::uint64_t total_bytes_downloaded = 0;
  std::uint64_t total_bytes_total = 0;
  bool reboot_required = false;
  std::vector<std::string> updates;
  std::vector<UpdateItemProgress> item_progress;
  struct Eula {
    std::string title;
    std::string text;
  };
  std::vector<Eula> accepted_eulas;
};

class UpdateManager {
private:
  class Impl;
  std::unique_ptr<Impl> impl;

public:
  UpdateManager();
  ~UpdateManager();

  UpdateManager(const UpdateManager &) = delete;
  UpdateManager &operator=(const UpdateManager &) = delete;

  void check_for_updates(bool install_when_found = false);
  void install_all_updates();
  void cancel();
  void set_fake_mode(bool enabled, bool simulate_resumed = false);
  UpdateSnapshot snapshot() const;
  std::string elapsed() const;
};

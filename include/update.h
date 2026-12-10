#pragma once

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

enum class UpdateItemResult {
  pending,
  succeeded,
  succeeded_with_errors,
  failed,
  aborted,
};

struct UpdateSnapshot {
  UpdateTaskState operation = UpdateTaskState::idle;
  std::string message;
  int progress = 0;
  bool reboot_required = false;
  int active_install_index = -1;
  std::vector<std::string> updates;
  std::vector<int> download_progress;
  std::vector<int> install_progress;
  std::vector<UpdateItemResult> install_results;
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

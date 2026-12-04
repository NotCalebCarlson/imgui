#pragma once

#include <memory>
#include <string>

enum class ActivationState {
  unknown,
  checking,
  activated,
  not_activated,
  activating,
  error,
};

struct ActivationSnapshot {
  ActivationState state = ActivationState::unknown;
  std::string status_text = "Not checked";
  std::string edition;
};

class ActivationManager {
private:
  class Impl;
  std::unique_ptr<Impl> impl;

public:
  ActivationManager();
  ~ActivationManager();

  ActivationManager(const ActivationManager &) = delete;
  ActivationManager &operator=(const ActivationManager &) = delete;

  void check_status(bool auto_activate_if_needed = false);
  void activate();
  void set_fake_mode(bool enabled);
  ActivationSnapshot snapshot() const;
};

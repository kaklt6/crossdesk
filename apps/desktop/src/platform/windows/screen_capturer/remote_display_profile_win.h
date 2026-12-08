/*
 * @Author: CrossDesk Custom Fork
 * @Date: 2026-12-08
 * Copyright (c) 2026, GPL-3.0
 */

#ifndef _REMOTE_DISPLAY_PROFILE_WIN_H_
#define _REMOTE_DISPLAY_PROFILE_WIN_H_

#include <Windows.h>

#include <cctype>
#include <string>
#include <vector>

#include "display_dpi_win.h"

namespace crossdesk {

struct RemoteDisplayProfileConfig {
  bool enabled = true;
  int width = 2388;
  int height = 1668;
  int dpi_scale = 150;
  bool use_virtual_display = true;
  std::string device_filter;

  bool operator==(const RemoteDisplayProfileConfig& other) const {
    return enabled == other.enabled && width == other.width &&
           height == other.height && dpi_scale == other.dpi_scale &&
           use_virtual_display == other.use_virtual_display &&
           device_filter == other.device_filter;
  }
  bool operator!=(const RemoteDisplayProfileConfig& other) const {
    return !(*this == other);
  }
};

inline bool MatchesRemoteDisplayDeviceFilter(const std::string& remote_id,
                                             const std::string& filter) {
  auto trim = [](std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
      s.erase(s.begin());
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
      s.pop_back();
    }
    return s;
  };
  const std::string trimmed_filter = trim(filter);
  if (trimmed_filter.empty()) {
    return true;
  }
  std::string normalized_id = remote_id;
  if (normalized_id.rfind("lan/", 0) == 0) {
    normalized_id = normalized_id.substr(4);
  }
  size_t pos = 0;
  while (pos < trimmed_filter.size()) {
    const size_t next = trimmed_filter.find_first_of(",; \t\r\n", pos);
    const std::string token = trim(trimmed_filter.substr(
        pos, next == std::string::npos ? std::string::npos : next - pos));
    if (!token.empty() && (token == remote_id || token == normalized_id)) {
      return true;
    }
    if (next == std::string::npos) {
      break;
    }
    pos = next + 1;
  }
  return false;
}

int RunWindowsRemoteDisplayGuard(int argc, char** argv);

class WindowsRemoteDisplayProfile {
 public:
  WindowsRemoteDisplayProfile() = default;
  ~WindowsRemoteDisplayProfile();

  WindowsRemoteDisplayProfile(const WindowsRemoteDisplayProfile&) = delete;
  WindowsRemoteDisplayProfile& operator=(const WindowsRemoteDisplayProfile&) = delete;

  bool Apply(const RemoteDisplayProfileConfig& config);
  bool PollReady();
  bool Restore();
  bool Active() const { return active_; }

 private:
  bool StartGuardProcess(int width, int height, int dpi_scale, std::string& error);
  void StopGuardProcess();
  bool ApplyDirectPhysical(const RemoteDisplayProfileConfig& config);
  void RestoreDirectPhysical();

  bool active_ = false;
  RemoteDisplayProfileConfig applied_config_{};

  // Child guard process state (virtual display isolation mode)
  HANDLE guard_process_ = nullptr;
  HANDLE guard_stop_ = nullptr;
  HANDLE guard_ready_ = nullptr;
  bool guard_ready_signaled_ = false;
  bool guard_failed_ = false;

  // Direct physical fallback state
  bool direct_mode_changed_ = false;
  std::wstring direct_device_name_;
  DEVMODEW saved_physical_mode_{};
  bool direct_dpi_saved_ = false;
  std::vector<WindowsDisplayDpiSnapshot> saved_dpi_snapshots_;
};

}  // namespace crossdesk

#endif  // _REMOTE_DISPLAY_PROFILE_WIN_H_

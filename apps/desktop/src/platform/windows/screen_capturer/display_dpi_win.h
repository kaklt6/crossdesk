/*
 * @Author: CrossDesk Custom Fork
 * @Date: 2026-12-08
 * Copyright (c) 2026, GPL-3.0
 */

#ifndef _DISPLAY_DPI_WIN_H_
#define _DISPLAY_DPI_WIN_H_

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace crossdesk {

// Undocumented CCD device-info extensions used by Windows Display Settings to
// inspect and change per-monitor DPI scaling without requiring sign-out.
inline constexpr int kDisplayConfigGetDpiScale = -3;
inline constexpr int kDisplayConfigSetDpiScale = -4;

struct DisplayConfigSourceDpiScaleGet {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  std::int32_t min_scale_rel;
  std::int32_t cur_scale_rel;
  std::int32_t max_scale_rel;
};

struct DisplayConfigSourceDpiScaleSet {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  std::int32_t scale_rel;
};

inline constexpr std::array<int, 12> kWindowsDpiScaleValues = {
    100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500};

inline int DpiScaleRelativeToPercent(std::int32_t min_rel, std::int32_t rel) {
  const int recommended_idx = static_cast<int>(std::abs(min_rel));
  const int index = std::clamp(recommended_idx + static_cast<int>(rel), 0,
                               static_cast<int>(kWindowsDpiScaleValues.size()) - 1);
  return kWindowsDpiScaleValues[static_cast<size_t>(index)];
}

inline std::int32_t DpiScalePercentToRelative(std::int32_t min_rel,
                                              std::int32_t max_rel,
                                              int target_percent) {
  const int recommended_idx = static_cast<int>(std::abs(min_rel));
  int best_idx = recommended_idx;
  int best_diff = 1000000;
  for (int i = 0; i < static_cast<int>(kWindowsDpiScaleValues.size()); ++i) {
    const int diff = std::abs(kWindowsDpiScaleValues[static_cast<size_t>(i)] - target_percent);
    if (diff < best_diff) {
      best_diff = diff;
      best_idx = i;
    }
  }
  const std::int32_t raw_rel = static_cast<std::int32_t>(best_idx - recommended_idx);
  return std::clamp(raw_rel, min_rel, max_rel);
}

struct WindowsDisplayDpiSnapshot {
  LUID adapter_id{};
  std::uint32_t source_id = 0;
  std::wstring gdi_device_name;
  std::int32_t cur_scale_rel = 0;
  int percent = 100;
};

inline bool GetWindowsDisplayDpi(LUID adapter_id, std::uint32_t source_id,
                                 std::int32_t& min_rel, std::int32_t& cur_rel,
                                 std::int32_t& max_rel) {
  DisplayConfigSourceDpiScaleGet packet{};
  packet.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigGetDpiScale);
  packet.header.size = sizeof(packet);
  packet.header.adapterId = adapter_id;
  packet.header.id = source_id;
  if (DisplayConfigGetDeviceInfo(&packet.header) != ERROR_SUCCESS) {
    return false;
  }
  min_rel = packet.min_scale_rel;
  cur_rel = packet.cur_scale_rel;
  max_rel = packet.max_scale_rel;
  return true;
}

inline bool SetWindowsDisplayDpiRelative(LUID adapter_id,
                                         std::uint32_t source_id,
                                         std::int32_t scale_rel) {
  DisplayConfigSourceDpiScaleSet packet{};
  packet.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigSetDpiScale);
  packet.header.size = sizeof(packet);
  packet.header.adapterId = adapter_id;
  packet.header.id = source_id;
  packet.scale_rel = scale_rel;
  return DisplayConfigSetDeviceInfo(&packet.header) == ERROR_SUCCESS;
}

inline bool SetWindowsDisplayDpiPercent(LUID adapter_id,
                                        std::uint32_t source_id,
                                        int target_percent) {
  if (target_percent <= 0) {
    return true;
  }
  std::int32_t min_rel = 0;
  std::int32_t cur_rel = 0;
  std::int32_t max_rel = 0;
  if (!GetWindowsDisplayDpi(adapter_id, source_id, min_rel, cur_rel, max_rel)) {
    return false;
  }
  const std::int32_t target_rel =
      DpiScalePercentToRelative(min_rel, max_rel, target_percent);
  if (target_rel == cur_rel) {
    return true;
  }
  return SetWindowsDisplayDpiRelative(adapter_id, source_id, target_rel);
}

inline std::vector<WindowsDisplayDpiSnapshot> QueryActiveWindowsDisplayDpi() {
  std::vector<WindowsDisplayDpiSnapshot> snapshots;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;

  for (int retry = 0; retry < 4; ++retry) {
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS ||
        path_count == 0) {
      return snapshots;
    }
    paths.resize(path_count);
    modes.resize(mode_count);
    const LONG result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                                           &mode_count, modes.data(), nullptr);
    if (result == ERROR_INSUFFICIENT_BUFFER) {
      continue;
    }
    if (result != ERROR_SUCCESS) {
      return snapshots;
    }
    paths.resize(path_count);
    break;
  }

  for (const auto& path : paths) {
    const auto already_seen = std::any_of(
        snapshots.begin(), snapshots.end(), [&](const WindowsDisplayDpiSnapshot& item) {
          return item.adapter_id.LowPart == path.sourceInfo.adapterId.LowPart &&
                 item.adapter_id.HighPart == path.sourceInfo.adapterId.HighPart &&
                 item.source_id == path.sourceInfo.id;
        });
    if (already_seen) {
      continue;
    }

    std::int32_t min_rel = 0;
    std::int32_t cur_rel = 0;
    std::int32_t max_rel = 0;
    if (!GetWindowsDisplayDpi(path.sourceInfo.adapterId, path.sourceInfo.id,
                              min_rel, cur_rel, max_rel)) {
      continue;
    }

    DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name{};
    source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    source_name.header.size = sizeof(source_name);
    source_name.header.adapterId = path.sourceInfo.adapterId;
    source_name.header.id = path.sourceInfo.id;
    std::wstring gdi_name;
    if (DisplayConfigGetDeviceInfo(&source_name.header) == ERROR_SUCCESS) {
      gdi_name = source_name.viewGdiDeviceName;
    }

    WindowsDisplayDpiSnapshot snapshot;
    snapshot.adapter_id = path.sourceInfo.adapterId;
    snapshot.source_id = path.sourceInfo.id;
    snapshot.gdi_device_name = std::move(gdi_name);
    snapshot.cur_scale_rel = cur_rel;
    snapshot.percent = DpiScaleRelativeToPercent(min_rel, cur_rel);
    snapshots.push_back(std::move(snapshot));
  }
  return snapshots;
}

inline bool RestoreWindowsDisplayDpi(
    const std::vector<WindowsDisplayDpiSnapshot>& snapshots) {
  if (snapshots.empty()) {
    return true;
  }
  const auto current = QueryActiveWindowsDisplayDpi();
  if (current.empty()) {
    return false;
  }
  bool all_ok = true;
  for (const auto& saved : snapshots) {
    auto target = std::find_if(current.begin(), current.end(), [&](const auto& item) {
      return !saved.gdi_device_name.empty() &&
             _wcsicmp(item.gdi_device_name.c_str(), saved.gdi_device_name.c_str()) == 0;
    });
    if (target == current.end()) {
      target = std::find_if(current.begin(), current.end(), [&](const auto& item) {
        return item.adapter_id.LowPart == saved.adapter_id.LowPart &&
               item.adapter_id.HighPart == saved.adapter_id.HighPart &&
               item.source_id == saved.source_id;
      });
    }
    if (target == current.end()) {
      all_ok = false;
      continue;
    }
    std::int32_t min_rel = 0;
    std::int32_t cur_rel = 0;
    std::int32_t max_rel = 0;
    if (!GetWindowsDisplayDpi(target->adapter_id, target->source_id, min_rel, cur_rel, max_rel)) {
      all_ok = false;
      continue;
    }
    const std::int32_t desired_rel =
        DpiScalePercentToRelative(min_rel, max_rel, saved.percent);
    if (cur_rel != desired_rel &&
        !SetWindowsDisplayDpiRelative(target->adapter_id, target->source_id, desired_rel)) {
      all_ok = false;
    }
  }
  return all_ok;
}

}  // namespace crossdesk

#endif  // _DISPLAY_DPI_WIN_H_

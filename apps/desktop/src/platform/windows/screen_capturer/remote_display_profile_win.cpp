/*
 * @Author: CrossDesk Custom Fork
 * @Date: 2026-12-08
 * Copyright (c) 2026, GPL-3.0
 */

#include "remote_display_profile_win.h"

#include <Windows.h>
#include <shellapi.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "../privacy/privacy_cursor_process.h"
#include "../privacy/privacy_display_off.h"
#include "../virtual_display/parsec_vdd_win.h"
#include "../virtual_display/usbmmidd_virtual_display.h"
#include "../virtual_display/virtual_display_provisioner.h"
#include "../windows_thread_dpi.h"
#include "rd_log.h"

namespace crossdesk {
namespace {

struct DisplayLayoutSnapshot {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;

  const DISPLAYCONFIG_MODE_INFO* SourceMode(const DISPLAYCONFIG_PATH_INFO& path) const {
    const auto index = path.sourceInfo.modeInfoIdx;
    if (index >= modes.size() ||
        modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
      return nullptr;
    }
    return &modes[index];
  }

  bool Read() {
    for (int retry = 0; retry < 4; ++retry) {
      UINT32 p = 0;
      UINT32 m = 0;
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &p, &m) != ERROR_SUCCESS ||
          p == 0) {
        return false;
      }
      paths.resize(p);
      modes.resize(m);
      const LONG result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &p, paths.data(),
                                             &m, modes.data(), nullptr);
      if (result == ERROR_INSUFFICIENT_BUFFER) {
        continue;
      }
      if (result != ERROR_SUCCESS || p == 0) {
        return false;
      }
      paths.resize(p);
      modes.resize(m);
      return true;
    }
    return false;
  }

  bool Apply() {
    return SetDisplayConfig(
               static_cast<UINT32>(paths.size()), paths.data(),
               static_cast<UINT32>(modes.size()), modes.data(),
               SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES) ==
           ERROR_SUCCESS;
  }
};

bool SameTarget(const DISPLAYCONFIG_PATH_TARGET_INFO& a,
                const DISPLAYCONFIG_PATH_TARGET_INFO& b) {
  return a.id == b.id && a.adapterId.LowPart == b.adapterId.LowPart &&
         a.adapterId.HighPart == b.adapterId.HighPart;
}

bool CoversRect(const RECT& outer, const RECT& inner) {
  return outer.left <= inner.left && outer.top <= inner.top &&
         outer.right >= inner.right && outer.bottom >= inner.bottom;
}

struct SavedMaximizedWindow {
  HWND hwnd = nullptr;
  DWORD thread = 0;
  DWORD process = 0;
  LONG frame_style = 0;
  UINT dpi = 96;
  RECT bounds{};
  MONITORINFOEXW monitor{};
  bool work_area_seen = false;

  bool Read(HWND window) {
    if (!IsWindowVisible(window) || !IsZoomed(window)) {
      return false;
    }
    hwnd = window;
    thread = GetWindowThreadProcessId(hwnd, &process);
    frame_style = GetWindowLongW(hwnd, GWL_STYLE) & (WS_OVERLAPPEDWINDOW | WS_POPUP);
    dpi = PrivacyWindowDpi(hwnd);
    monitor.cbSize = sizeof(monitor);
    return thread != 0 && (frame_style & WS_THICKFRAME) && !(frame_style & WS_POPUP) &&
           GetWindowRect(hwnd, &bounds) &&
           GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL), &monitor);
  }

  static BOOL CALLBACK Save(HWND hwnd, LPARAM context) {
    SavedMaximizedWindow window{};
    if (window.Read(hwnd) && CoversRect(window.bounds, window.monitor.rcWork) &&
        !CoversRect(window.bounds, window.monitor.rcMonitor)) {
      reinterpret_cast<std::vector<SavedMaximizedWindow>*>(context)->push_back(window);
    }
    return TRUE;
  }

  bool RestoreIfReady() {
    SavedMaximizedWindow current{};
    if (!current.Read(hwnd) || current.thread != thread || current.process != process ||
        current.frame_style != frame_style) {
      return true;
    }
    const bool matched = current.dpi == dpi &&
                         lstrcmpiW(current.monitor.szDevice, monitor.szDevice) == 0 &&
                         EqualRect(&current.monitor.rcMonitor, &monitor.rcMonitor) &&
                         EqualRect(&current.monitor.rcWork, &monitor.rcWork);
    const bool ready = matched && work_area_seen;
    work_area_seen = matched;
    if (!ready) {
      return false;
    }
    if (!CoversRect(current.bounds, monitor.rcMonitor) ||
        EqualRect(&current.bounds, &monitor.rcMonitor)) {
      return true;
    }
    SetWindowPos(hwnd, nullptr, bounds.left, bounds.top,
                 bounds.right - bounds.left, bounds.bottom - bounds.top,
                 SWP_ASYNCWINDOWPOS | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    return true;
  }
};

struct ScopedHandle {
  HANDLE value = nullptr;
  ~ScopedHandle() {
    if (value) {
      CloseHandle(value);
    }
  }
};

HANDLE ParseHandleArg(const char* arg) {
  uintptr_t value = 0;
  const char* end = arg + std::strlen(arg);
  const auto parsed = std::from_chars(arg, end, value);
  return parsed.ec == std::errc{} && parsed.ptr == end
             ? reinterpret_cast<HANDLE>(value)
             : nullptr;
}

int ParseIntArg(const char* arg, int fallback) {
  int value = fallback;
  const char* end = arg + std::strlen(arg);
  const auto parsed = std::from_chars(arg, end, value);
  return parsed.ec == std::errc{} && parsed.ptr == end ? value : fallback;
}

bool FindPrimaryPhysicalDisplay(std::wstring& device_name, DEVMODEW& current_mode,
                                bool& has_mode) {
  has_mode = false;
  for (DWORD index = 0; index < 64; ++index) {
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) {
      break;
    }
    if (!(adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
      continue;
    }
    if (IsUsbmmiddAdapter(adapter.DeviceString, adapter.DeviceID) ||
        IsParsecVddAdapter(adapter.DeviceString, adapter.DeviceID)) {
      continue;
    }
    if ((adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) || device_name.empty()) {
      device_name = adapter.DeviceName;
      if (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
        break;
      }
    }
  }
  if (device_name.empty()) {
    return false;
  }
  current_mode = {};
  current_mode.dmSize = sizeof(current_mode);
  has_mode = EnumDisplaySettingsW(device_name.c_str(), ENUM_CURRENT_SETTINGS,
                                  &current_mode) != FALSE;
  return has_mode;
}

bool SupportsPhysicalResolution(const std::wstring& device_name,
                                  const DEVMODEW& current, int width, int height,
                                  DEVMODEW& matched_mode) {
  for (DWORD index = 0; index < 4096; ++index) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(device_name.c_str(), index, &mode)) {
      break;
    }
    if (mode.dmBitsPerPel != current.dmBitsPerPel ||
        (mode.dmDisplayFlags & DM_INTERLACED)) {
      continue;
    }
    if (static_cast<int>(mode.dmPelsWidth) == width &&
        static_cast<int>(mode.dmPelsHeight) == height) {
      mode.dmPosition = current.dmPosition;
      mode.dmDisplayOrientation = current.dmDisplayOrientation;
      mode.dmDisplayFixedOutput = current.dmDisplayFixedOutput;
      mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                      DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY |
                      (current.dmFields & (DM_POSITION | DM_DISPLAYORIENTATION |
                                           DM_DISPLAYFIXEDOUTPUT));
      matched_mode = mode;
      return true;
    }
  }
  return false;
}

void RefitMaximizedWindowsToWorkArea(std::unordered_set<HWND>* refitted) {
  HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
  RECT tray_rect{};
  const bool tray_visible = tray && IsWindowVisible(tray) && GetWindowRect(tray, &tray_rect);
  APPBARDATA abd{};
  abd.cbSize = sizeof(abd);
  const bool auto_hide = (SHAppBarMessage(ABM_GETSTATE, &abd) & ABS_AUTOHIDE) != 0;

  if (tray_visible && !auto_hide) {
    if ((GetWindowLongW(tray, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
      SetWindowPos(tray, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    HMONITOR tray_mon = MonitorFromWindow(tray, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (tray_mon && GetMonitorInfoW(tray_mon, &mi) &&
        EqualRect(&mi.rcWork, &mi.rcMonitor)) {
      RECT work = mi.rcMonitor;
      const int tray_h = tray_rect.bottom - tray_rect.top;
      const int tray_w = tray_rect.right - tray_rect.left;
      if (tray_h > 0 && tray_h < 220 && tray_rect.bottom >= mi.rcMonitor.bottom - 4) {
        work.bottom = tray_rect.top;
      } else if (tray_h > 0 && tray_h < 220 && tray_rect.top <= mi.rcMonitor.top + 4) {
        work.top = tray_rect.bottom;
      } else if (tray_w > 0 && tray_w < 300 && tray_rect.left <= mi.rcMonitor.left + 4) {
        work.left = tray_rect.right;
      } else if (tray_w > 0 && tray_w < 300 && tray_rect.right >= mi.rcMonitor.right - 4) {
        work.right = tray_rect.left;
      }
      if (!EqualRect(&work, &mi.rcMonitor)) {
        SystemParametersInfoW(SPI_SETWORKAREA, 0, &work, SPIF_SENDCHANGE);
      }
    }
  }

  EnumWindows(
      [](HWND hwnd, LPARAM context) -> BOOL {
        auto* seen = reinterpret_cast<std::unordered_set<HWND>*>(context);
        if (!IsWindowVisible(hwnd) || !IsZoomed(hwnd)) {
          if (seen) seen->erase(hwnd);
          return TRUE;
        }
        const LONG style = GetWindowLongW(hwnd, GWL_STYLE);
        if (!(style & WS_THICKFRAME) || (style & WS_POPUP)) {
          return TRUE;
        }
        RECT rect{};
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetWindowRect(hwnd, &rect) ||
            !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
                             &monitor)) {
          return TRUE;
        }
        if (EqualRect(&monitor.rcWork, &monitor.rcMonitor)) {
          return TRUE;
        }
        // Account for up to ~16 px invisible DWM resize border at 175% DPI.
        if (rect.bottom > monitor.rcWork.bottom + 24 ||
            rect.top < monitor.rcWork.top - 24 ||
            rect.left < monitor.rcWork.left - 24 ||
            rect.right > monitor.rcWork.right + 24) {
          if (seen && !seen->insert(hwnd).second) {
            return TRUE;
          }
          ShowWindowAsync(hwnd, SW_RESTORE);
          Sleep(60);
          ShowWindowAsync(hwnd, SW_MAXIMIZE);
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(refitted));
}

}  // namespace

int RunWindowsRemoteDisplayGuard(int argc, char** argv) {
  // Args: <exe> --windows-remote-display-guard <parent> <stop> <ready> <w> <h> <dpi>
  if (argc != 8) {
    return ERROR_INVALID_PARAMETER;
  }
  HANDLE watched[] = {ParseHandleArg(argv[2]), ParseHandleArg(argv[3])};
  HANDLE ready = ParseHandleArg(argv[4]);
  if (!watched[0] || !watched[1] || !ready ||
      WaitForMultipleObjects(2, watched, FALSE, 0) != WAIT_TIMEOUT) {
    return ERROR_INVALID_HANDLE;
  }
  const int target_width = std::clamp(ParseIntArg(argv[5], 2388), 640, 7680);
  const int target_height = std::clamp(ParseIntArg(argv[6], 1580), 480, 4320);
  const int target_dpi = ParseIntArg(argv[7], 175);

  ScopedHandle owner{
      CreateMutexW(nullptr, TRUE, L"Local\\CrossDesk.RemoteDisplayProfile")};
  if (!owner.value || GetLastError() == ERROR_ALREADY_EXISTS) {
    return ERROR_BUSY;
  }

  LOG_INFO("Remote display guard: starting for {}x{} @ {}%",
           target_width, target_height, target_dpi);
  DisplayLayoutSnapshot original;
  if (!original.Read()) {
    LOG_ERROR("Remote display guard: failed to read original display layout");
    return ERROR_BAD_CONFIGURATION;
  }
  const auto original_dpi = QueryActiveWindowsDisplayDpi();

  ScopedWindowsPhysicalCoordinates coordinates;
  std::vector<SavedMaximizedWindow> maximized;
  if (coordinates.active()) {
    EnumWindows(SavedMaximizedWindow::Save, reinterpret_cast<LPARAM>(&maximized));
  }
  RECT taskbar{};
  const bool track_taskbar = !maximized.empty() &&
      GetWindowRect(FindWindowW(L"Shell_TrayWnd", nullptr), &taskbar) &&
      !IsRectEmpty(&taskbar);

  ParsecVddSession parsec_vdd;
  VirtualDisplayProvisioner display;
  std::string parsec_error;
  std::string error;

  const bool already_has_parsec = std::any_of(
      original.paths.begin(), original.paths.end(), [](const auto& path) {
        return path.targetInfo.targetAvailable &&
               (IsParsecVddDisplayTarget(path.targetInfo) ||
                IsParsecVddSourceDevice(path));
      });
  bool using_parsec = false;
  if (!already_has_parsec) {
    using_parsec =
        parsec_vdd.Start(target_width, target_height, 120, &parsec_error);
    if (!using_parsec) {
      LOG_INFO("Remote display guard: ParsecVDD unavailable ({}), using usbmmidd",
               parsec_error);
    }
  } else {
    using_parsec = true;
  }

  const auto usable_target = [&](const auto& path) {
    if (!path.targetInfo.targetAvailable) {
      return false;
    }
    if (using_parsec) {
      return IsParsecVddDisplayTarget(path.targetInfo) ||
             IsParsecVddSourceDevice(path);
    }
    return IsUsbmmiddDisplayTarget(path.targetInfo);
  };

  const VirtualDisplayMode requested{target_width, target_height};
  DisplayLayoutSnapshot active;
  DISPLAYCONFIG_PATH_INFO selected{};

  if (using_parsec && !already_has_parsec) {
    const ULONGLONG parsec_deadline = GetTickCount64() + 5000;
    do {
      if (active.Read()) {
        const auto target = std::find_if(active.paths.begin(), active.paths.end(),
                                         usable_target);
        if (target != active.paths.end()) {
          selected = *target;
          break;
        }
      }
      if (WaitForMultipleObjects(2, watched, FALSE, 100) != WAIT_TIMEOUT) {
        parsec_vdd.Stop();
        return ERROR_CANCELLED;
      }
    } while (GetTickCount64() < parsec_deadline);

    if (!(selected.flags & DISPLAYCONFIG_PATH_ACTIVE)) {
      LOG_WARN("Remote display guard: ParsecVDD target did not appear; falling back to usbmmidd");
      parsec_vdd.Stop();
      using_parsec = false;
      selected = {};
    }
  }

  if (!using_parsec) {
    const bool needs_display =
        std::none_of(original.paths.begin(), original.paths.end(), usable_target);
    if (needs_display) {
      ScopedHandle finished{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      if (!finished.value) {
        return GetLastError();
      }
      std::thread cancellation([&] {
        HANDLE handles[] = {finished.value, watched[0], watched[1]};
        if (WaitForMultipleObjects(3, handles, FALSE, INFINITE) != WAIT_OBJECT_0) {
          display.RequestCancel();
        }
      });
      const bool acquired = display.Acquire(requested, &error);
      SetEvent(finished.value);
      cancellation.join();
      if (!acquired) {
        LOG_ERROR("Remote display guard: virtual display failed: {}", error);
        return ERROR_DEVICE_NOT_AVAILABLE;
      }
    }

    const ULONGLONG deadline = GetTickCount64() + 5000;
    do {
      if (active.Read()) {
        const auto target = std::find_if(active.paths.begin(), active.paths.end(),
                                         usable_target);
        if (target != active.paths.end()) {
          selected = *target;
          break;
        }
      }
      if (WaitForMultipleObjects(2, watched, FALSE, 100) != WAIT_TIMEOUT) {
        display.Release();
        return ERROR_CANCELLED;
      }
    } while (GetTickCount64() < deadline);
  }

  if (!(selected.flags & DISPLAYCONFIG_PATH_ACTIVE)) {
    parsec_vdd.Stop();
    display.Release();
    return ERROR_NOT_FOUND;
  }
  const auto* current_mode = active.SourceMode(selected);
  if (!current_mode) {
    parsec_vdd.Stop();
    display.Release();
    return ERROR_BAD_CONFIGURATION;
  }

  auto mode = *current_mode;
  auto& source = mode.sourceMode;
  DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name{};
  source_name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
                        sizeof(source_name), selected.sourceInfo.adapterId,
                        selected.sourceInfo.id};
  VirtualDisplayMode chosen{};
  if (DisplayConfigGetDeviceInfo(&source_name.header) == ERROR_SUCCESS &&
      ChooseUsbmmiddDisplayMode(source_name.viewGdiDeviceName, requested, &chosen)) {
    source.width = static_cast<UINT32>(chosen.width);
    source.height = static_cast<UINT32>(chosen.height);
    LOG_INFO("Remote display guard: {} chose {}x{} (requested {}x{})",
             using_parsec ? "ParsecVDD" : "usbmmidd",
             chosen.width, chosen.height, requested.width, requested.height);
  } else {
    LOG_WARN("Remote display guard: requested {}x{} unavailable on {}, keeping {}x{}",
             requested.width, requested.height,
             using_parsec ? "ParsecVDD" : "usbmmidd",
             source.width, source.height);
  }
  source.position = {0, 0};
  selected.sourceInfo.modeInfoIdx = 0;
  selected.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;

  if (WaitForMultipleObjects(2, watched, FALSE, 0) != WAIT_TIMEOUT) {
    parsec_vdd.Stop();
    display.Release();
    return ERROR_CANCELLED;
  }
  const LONG sdc_res = SetDisplayConfig(
      1, &selected, 1, &mode,
      SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
  if (sdc_res != ERROR_SUCCESS) {
    LOG_ERROR("Remote display guard: SetDisplayConfig failed, error={}", sdc_res);
    parsec_vdd.Stop();
    display.Release();
    return ERROR_BAD_CONFIGURATION;
  }

  int applied_hz = 0;
  for (int attempt = 0; attempt < 5; ++attempt) {
    DisplayLayoutSnapshot settled_hz;
    if (settled_hz.Read() && settled_hz.paths.size() == 1) {
      auto& active_path = settled_hz.paths.front();
      DISPLAYCONFIG_SOURCE_DEVICE_NAME settled_source{};
      settled_source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
                               sizeof(settled_source),
                               active_path.sourceInfo.adapterId,
                               active_path.sourceInfo.id};
      int current_hz = 0;
      int best_hz = 0;
      if (DisplayConfigGetDeviceInfo(&settled_source.header) == ERROR_SUCCESS &&
          QueryBestRefreshRateForResolution(
              settled_source.viewGdiDeviceName, static_cast<int>(source.width),
              static_cast<int>(source.height), 120, &current_hz, &best_hz)) {
        applied_hz = current_hz;
        if (best_hz > current_hz) {
          // Update refresh rate atomically through SetDisplayConfig so Windows
          // keeps the isolated single-display topology intact (calling
          // ChangeDisplaySettingsExW would reload persisted multi-display state
          // and wake the physical monitor).
          active_path.targetInfo.refreshRate.Numerator =
              static_cast<UINT32>(best_hz);
          active_path.targetInfo.refreshRate.Denominator = 1;
          const UINT32 target_idx = active_path.targetInfo.modeInfoIdx;
          if (target_idx < settled_hz.modes.size() &&
              settled_hz.modes[target_idx].infoType ==
                  DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            auto& sig = settled_hz.modes[target_idx]
                            .targetMode.targetVideoSignalInfo;
            sig.vSyncFreq.Numerator = static_cast<UINT32>(best_hz);
            sig.vSyncFreq.Denominator = 1;
          } else {
            active_path.targetInfo.modeInfoIdx =
                DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
          }
          if (SetDisplayConfig(
                  static_cast<UINT32>(settled_hz.paths.size()),
                  settled_hz.paths.data(),
                  static_cast<UINT32>(settled_hz.modes.size()),
                  settled_hz.modes.data(),
                  SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG |
                      SDC_ALLOW_CHANGES) == ERROR_SUCCESS) {
            applied_hz = best_hz;
          }
        }
        break;
      }
    }
    Sleep(100);
  }
  LOG_INFO("Remote display guard: active {} {}x{} @ {} Hz",
           using_parsec ? "ParsecVDD" : "usbmmidd",
           source.width, source.height, applied_hz);

  // Apply system DPI scaling (e.g., 175%) on the isolated virtual source.
  if (target_dpi > 0) {
    for (int attempt = 0; attempt < 15; ++attempt) {
      DisplayLayoutSnapshot settled;
      if (settled.Read() && !settled.paths.empty()) {
        const auto& active_path = settled.paths.front();
        if (SetWindowsDisplayDpiPercent(active_path.sourceInfo.adapterId,
                                        active_path.sourceInfo.id, target_dpi)) {
          LOG_INFO("Remote display guard: set {}x{} @ {}% DPI",
                   source.width, source.height, target_dpi);
          break;
        }
      }
      Sleep(100);
    }
  }

  SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
  Sleep(250);
  std::unordered_set<HWND> refitted_windows;
  RefitMaximizedWindowsToWorkArea(&refitted_windows);

  DWORD result = ERROR_SUCCESS;
  bool announced = false;
  int invalid_ticks = 0;
  int refit_ticks = 0;
  do {
    const bool read_ok = active.Read();
    const bool valid_topology =
        read_ok && active.paths.size() == 1 &&
        active.paths[0].targetInfo.targetAvailable &&
        SameTarget(active.paths.front().targetInfo, selected.targetInfo);
    if (!valid_topology) {
      ++invalid_ticks;
      if (invalid_ticks >= 15) {
        LOG_WARN(
            "Remote display guard: topology lost (read_ok={}, paths={}, "
            "avail={}, same={})",
            read_ok, active.paths.size(),
            (!active.paths.empty() && active.paths[0].targetInfo.targetAvailable),
            (!active.paths.empty() &&
             SameTarget(active.paths.front().targetInfo, selected.targetInfo)));
        result = ERROR_INVALID_STATE;
        break;
      }
      continue;
    }
    invalid_ticks = 0;
    if (!announced) {
      if (!SetEvent(ready)) {
        result = GetLastError();
        break;
      }
      announced = true;
    }
    if (++refit_ticks % 5 == 0) {
      RefitMaximizedWindowsToWorkArea(&refitted_windows);
    }
  } while (WaitForMultipleObjects(2, watched, FALSE, 100) == WAIT_TIMEOUT);

  SetEvent(watched[1]);
  parsec_vdd.Stop();
  display.Release();

  bool restored = original.Apply();
  for (int attempt = 0; !restored && attempt < 10; ++attempt) {
    Sleep(100);
    restored = original.Apply();
  }
  while (!restored) {
    if (SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT) ==
        ERROR_SUCCESS) {
      restored = true;
      break;
    }
    Sleep(500);
    restored = original.Apply();
  }

  if (restored && !original_dpi.empty()) {
    for (int attempt = 0; attempt < 20; ++attempt) {
      if (RestoreWindowsDisplayDpi(original_dpi)) {
        LOG_INFO("Remote display guard: restored original layout and DPI scale");
        break;
      }
      Sleep(100);
    }
  }

  if (restored && !maximized.empty()) {
    for (int attempt = 0; !maximized.empty() && attempt < 30; ++attempt) {
      Sleep(100);
      RECT current{};
      if (track_taskbar &&
          (!GetWindowRect(FindWindowW(L"Shell_TrayWnd", nullptr), &current) ||
           !EqualRect(&current, &taskbar))) {
        for (auto& window : maximized) {
          window.work_area_seen = false;
        }
        continue;
      }
      for (auto it = maximized.begin(); it != maximized.end();) {
        if (it->RestoreIfReady()) {
          it = maximized.erase(it);
        } else {
          ++it;
        }
      }
    }
  }
  return result;
}

WindowsRemoteDisplayProfile::~WindowsRemoteDisplayProfile() { Restore(); }

bool WindowsRemoteDisplayProfile::StartGuardProcess(int width, int height,
                                                    int dpi_scale,
                                                    std::string& error) {
  ScopedHandle parent;
  ScopedHandle stop;
  ScopedHandle ready;
  SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
  stop.value = CreateEventW(&security, TRUE, FALSE, nullptr);
  ready.value = CreateEventW(&security, TRUE, FALSE, nullptr);
  if (!stop.value || !ready.value ||
      !DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(),
                       GetCurrentProcess(), &parent.value, SYNCHRONIZE, TRUE, 0)) {
    error = "Cannot create remote display guard handles";
    return false;
  }

  std::vector<wchar_t> path(32768);
  const DWORD length =
      GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (!length || length >= path.size()) {
    error = "Cannot locate executable path";
    return false;
  }

  HANDLE inherited[] = {parent.value, stop.value, ready.value};
  SIZE_T bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
  std::vector<BYTE> storage(bytes);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.lpAttributeList =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) {
    error = "Cannot initialize guard process attributes";
    return false;
  }

  std::wstring command =
      L"\"" + std::wstring(path.data()) + L"\" --windows-remote-display-guard";
  for (HANDLE h : inherited) {
    command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(h));
  }
  command += L" " + std::to_wstring(width) + L" " + std::to_wstring(height) +
             L" " + std::to_wstring(dpi_scale);

  PROCESS_INFORMATION child{};
  bool fallback = false;
  const bool ok =
      UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                sizeof(inherited), nullptr, nullptr) &&
      CreatePrivacyCursorProcess(path.data(), command, startup, child, fallback);
  DeleteProcThreadAttributeList(startup.lpAttributeList);
  if (!ok) {
    error = "Cannot launch remote display guard process";
    return false;
  }

  CloseHandle(child.hThread);
  guard_process_ = child.hProcess;
  guard_stop_ = stop.value;
  guard_ready_ = ready.value;
  guard_ready_signaled_ = false;
  guard_failed_ = false;
  stop.value = nullptr;
  ready.value = nullptr;
  return true;
}

void WindowsRemoteDisplayProfile::StopGuardProcess() {
  if (!guard_process_) {
    return;
  }
  if (guard_stop_) {
    SetEvent(guard_stop_);
  }
  WaitForSingleObject(guard_process_, 6000);
  CloseHandle(guard_process_);
  guard_process_ = nullptr;
  if (guard_stop_) {
    CloseHandle(guard_stop_);
    guard_stop_ = nullptr;
  }
  if (guard_ready_) {
    CloseHandle(guard_ready_);
    guard_ready_ = nullptr;
  }
  guard_ready_signaled_ = false;
  guard_failed_ = false;
}

bool WindowsRemoteDisplayProfile::ApplyDirectPhysical(
    const RemoteDisplayProfileConfig& config) {
  std::wstring device_name;
  DEVMODEW current{};
  if (!FindPrimaryPhysicalDisplay(device_name, current, direct_mode_changed_)) {
    direct_mode_changed_ = false;
    return false;
  }
  direct_device_name_ = device_name;
  saved_physical_mode_ = current;
  saved_dpi_snapshots_ = QueryActiveWindowsDisplayDpi();
  direct_dpi_saved_ = !saved_dpi_snapshots_.empty();

  DEVMODEW matched{};
  if (SupportsPhysicalResolution(device_name, current, config.width, config.height,
                                 matched) &&
      (static_cast<int>(current.dmPelsWidth) != config.width ||
       static_cast<int>(current.dmPelsHeight) != config.height)) {
    if (ChangeDisplaySettingsExW(device_name.c_str(), &matched, nullptr, CDS_TEST,
                                 nullptr) == DISP_CHANGE_SUCCESSFUL &&
        ChangeDisplaySettingsExW(device_name.c_str(), &matched, nullptr, 0,
                                 nullptr) == DISP_CHANGE_SUCCESSFUL) {
      LOG_INFO("Remote display: switched physical display '{}' to {}x{}",
               "primary", config.width, config.height);
    } else {
      direct_mode_changed_ = false;
    }
  } else {
    direct_mode_changed_ = false;
  }

  if (config.dpi_scale > 0) {
    const auto active_dpi = QueryActiveWindowsDisplayDpi();
    for (const auto& entry : active_dpi) {
      if (_wcsicmp(entry.gdi_device_name.c_str(), device_name.c_str()) == 0 ||
          active_dpi.size() == 1) {
        if (SetWindowsDisplayDpiPercent(entry.adapter_id, entry.source_id,
                                        config.dpi_scale)) {
          LOG_INFO("Remote display: set physical DPI scaling to {}%",
                   config.dpi_scale);
        }
        break;
      }
    }
  }
  return true;
}

void WindowsRemoteDisplayProfile::RestoreDirectPhysical() {
  if (direct_mode_changed_ && !direct_device_name_.empty()) {
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (EnumDisplaySettingsW(direct_device_name_.c_str(), ENUM_CURRENT_SETTINGS,
                               &current) &&
        (current.dmPelsWidth != saved_physical_mode_.dmPelsWidth ||
         current.dmPelsHeight != saved_physical_mode_.dmPelsHeight)) {
      ChangeDisplaySettingsExW(direct_device_name_.c_str(), &saved_physical_mode_,
                               nullptr, 0, nullptr);
    }
    direct_mode_changed_ = false;
  }
  if (direct_dpi_saved_) {
    for (int attempt = 0; attempt < 10; ++attempt) {
      if (RestoreWindowsDisplayDpi(saved_dpi_snapshots_)) {
        break;
      }
      Sleep(100);
    }
    saved_dpi_snapshots_.clear();
    direct_dpi_saved_ = false;
  }
}

bool WindowsRemoteDisplayProfile::Apply(const RemoteDisplayProfileConfig& config) {
  if (!config.enabled) {
    Restore();
    return false;
  }
  if (active_ && applied_config_ == config) {
    if (guard_process_) {
      DWORD code = 0;
      if (GetExitCodeProcess(guard_process_, &code) && code == STILL_ACTIVE) {
        return true;
      }
      LOG_WARN("Remote display guard exited (code={}); falling back to direct DPI",
               code);
      StopGuardProcess();
      guard_failed_ = true;
      ApplyDirectPhysical(config);
    }
    return true;
  }

  Restore();
  applied_config_ = config;
  active_ = true;
  guard_failed_ = false;

  if (GetWindowsPrivacyOutputState() != PrivacyOutputState::inactive) {
    LOG_INFO("Remote display: privacy isolation active; applying DPI scale {}%",
             config.dpi_scale);
    saved_dpi_snapshots_ = QueryActiveWindowsDisplayDpi();
    direct_dpi_saved_ = !saved_dpi_snapshots_.empty();
    if (config.dpi_scale > 0 && !saved_dpi_snapshots_.empty()) {
      SetWindowsDisplayDpiPercent(saved_dpi_snapshots_.front().adapter_id,
                                  saved_dpi_snapshots_.front().source_id,
                                  config.dpi_scale);
    }
    return true;
  }

  std::wstring primary_name;
  DEVMODEW current{};
  DEVMODEW matched{};
  bool has_primary_mode = false;
  const bool has_primary =
      FindPrimaryPhysicalDisplay(primary_name, current, has_primary_mode);
  const bool native_supported =
      has_primary &&
      SupportsPhysicalResolution(primary_name, current, config.width, config.height,
                                 matched);

  if (!native_supported && config.use_virtual_display && !guard_failed_) {
    std::string error;
    if (StartGuardProcess(config.width, config.height, config.dpi_scale, error)) {
      LOG_INFO("Remote display: started virtual display guard for {}x{} @ {}%",
               config.width, config.height, config.dpi_scale);
      HANDLE wait_handles[] = {guard_ready_, guard_process_};
      const DWORD wait_res = WaitForMultipleObjects(2, wait_handles, FALSE, 2000);
      if (wait_res == WAIT_OBJECT_0) {
        guard_ready_signaled_ = true;
        return true;
      }
      if (wait_res == WAIT_OBJECT_0 + 1) {
        DWORD code = 0;
        GetExitCodeProcess(guard_process_, &code);
        LOG_WARN("Remote display guard exited early (code={}); falling back to direct DPI",
                 code);
        StopGuardProcess();
        guard_failed_ = true;
      } else {
        return true;
      }
    } else {
      LOG_WARN("Remote display: virtual guard launch failed ({}), using direct DPI",
               error);
    }
  }

  ApplyDirectPhysical(config);
  return true;
}

bool WindowsRemoteDisplayProfile::PollReady() {
  if (!active_ || !guard_process_) {
    return false;
  }
  DWORD code = 0;
  if (!GetExitCodeProcess(guard_process_, &code) || code != STILL_ACTIVE) {
    LOG_WARN("Remote display guard failed (code={}); falling back to direct DPI",
             code);
    StopGuardProcess();
    guard_failed_ = true;
    ApplyDirectPhysical(applied_config_);
    return true;
  }
  if (!guard_ready_signaled_ && guard_ready_ &&
      WaitForSingleObject(guard_ready_, 0) == WAIT_OBJECT_0) {
    guard_ready_signaled_ = true;
    return true;
  }
  return false;
}

bool WindowsRemoteDisplayProfile::Restore() {
  guard_failed_ = false;
  if (!active_) {
    return true;
  }
  StopGuardProcess();
  RestoreDirectPhysical();
  active_ = false;
  applied_config_ = {};
  return true;
}

}  // namespace crossdesk

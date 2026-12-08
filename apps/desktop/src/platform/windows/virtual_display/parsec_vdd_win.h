/*
 * @Author: CrossDesk Custom Fork
 * @Date: 2026-12-08
 * Copyright (c) 2026, GPL-3.0
 */

#ifndef CROSSDESK_PARSEC_VDD_WIN_H_
#define CROSSDESK_PARSEC_VDD_WIN_H_

// clang-format off
#include <Windows.h>
#include <SetupAPI.h>
// clang-format on

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <string>
#include <thread>
#include <vector>

#include "rd_log.h"

namespace crossdesk {

namespace parsec_vdd_detail {

// {00b41627-04c4-429e-a26e-0265cf50c8fa}
inline constexpr GUID kParsecVddAdapterGuid = {
    0x00b41627,
    0x04c4,
    0x429e,
    {0xa2, 0x6e, 0x02, 0x65, 0xcf, 0x50, 0xc8, 0xfa}};

inline constexpr DWORD kParsecVddIoctlAdd = 0x0022e004;
inline constexpr DWORD kParsecVddIoctlRemove = 0x0022a008;
inline constexpr DWORD kParsecVddIoctlUpdate = 0x0022a00c;
inline constexpr DWORD kParsecVddIoctlVersion = 0x0022e010;

inline constexpr wchar_t kParsecVddRegistryRoot[] = L"SOFTWARE\\Parsec\\vdd";

inline bool ContainsCaseInsensitive(const wchar_t* haystack,
                                    const wchar_t* needle) {
  if (!haystack || !needle || !*needle) return false;
  const std::wstring h(haystack);
  const std::wstring n(needle);
  auto it = std::search(h.begin(), h.end(), n.begin(), n.end(),
                        [](wchar_t a, wchar_t b) {
                          return std::towlower(a) == std::towlower(b);
                        });
  return it != h.end();
}

inline bool WriteDwordValue(HKEY key, const wchar_t* name, DWORD value) {
  return RegSetValueExW(key, name, 0, REG_DWORD,
                        reinterpret_cast<const BYTE*>(&value),
                        sizeof(value)) == ERROR_SUCCESS;
}

inline void WriteModeSlotIfMissingOrCustom(HKEY root, const wchar_t* subkey,
                                           int width, int height, int hz,
                                           bool overwrite) {
  HKEY slot = nullptr;
  DWORD disposition = 0;
  if (RegCreateKeyExW(root, subkey, 0, nullptr, 0,
                      KEY_READ | KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr,
                      &slot, &disposition) != ERROR_SUCCESS) {
    return;
  }
  if (overwrite || disposition == REG_CREATED_NEW_KEY) {
    WriteDwordValue(slot, L"width", static_cast<DWORD>(width));
    WriteDwordValue(slot, L"height", static_cast<DWORD>(height));
    WriteDwordValue(slot, L"hz", static_cast<DWORD>(hz));
  }
  RegCloseKey(slot);
}

}  // namespace parsec_vdd_detail

inline bool IsParsecVddAdapter(const wchar_t* device_string,
                               const wchar_t* device_id) {
  return parsec_vdd_detail::ContainsCaseInsensitive(device_string,
                                                    L"Parsec Virtual Display") ||
         parsec_vdd_detail::ContainsCaseInsensitive(device_string,
                                                    L"ParsecVDA") ||
         parsec_vdd_detail::ContainsCaseInsensitive(device_id,
                                                    L"Parsec\\VDA") ||
         parsec_vdd_detail::ContainsCaseInsensitive(device_id, L"PSCCDD");
}

inline bool IsParsecVddDisplayTarget(
    const DISPLAYCONFIG_PATH_TARGET_INFO& target) {
  DISPLAYCONFIG_TARGET_DEVICE_NAME target_name{};
  target_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
  target_name.header.size = sizeof(target_name);
  target_name.header.adapterId = target.adapterId;
  target_name.header.id = target.id;
  if (DisplayConfigGetDeviceInfo(&target_name.header) != ERROR_SUCCESS) {
    return false;
  }
  return parsec_vdd_detail::ContainsCaseInsensitive(
             target_name.monitorDevicePath, L"PSCCDD") ||
         parsec_vdd_detail::ContainsCaseInsensitive(
             target_name.monitorDevicePath, L"PARSEC") ||
         parsec_vdd_detail::ContainsCaseInsensitive(
             target_name.monitorFriendlyDeviceName, L"Parsec");
}

inline bool IsParsecVddSourceDevice(const DISPLAYCONFIG_PATH_INFO& path) {
  DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name{};
  source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
  source_name.header.size = sizeof(source_name);
  source_name.header.adapterId = path.sourceInfo.adapterId;
  source_name.header.id = path.sourceInfo.id;
  if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS) {
    return false;
  }
  for (DWORD index = 0; index < 128; ++index) {
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) {
      break;
    }
    if (_wcsicmp(device.DeviceName, source_name.viewGdiDeviceName) == 0) {
      return IsParsecVddAdapter(device.DeviceString, device.DeviceID);
    }
  }
  return false;
}

inline bool EnsureParsecVddCustomMode(int width, int height, int hz = 120) {
  HKEY root = nullptr;
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                      parsec_vdd_detail::kParsecVddRegistryRoot, 0, nullptr, 0,
                      KEY_READ | KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr,
                      &root, nullptr) != ERROR_SUCCESS) {
    return false;
  }
  parsec_vdd_detail::WriteModeSlotIfMissingOrCustom(root, L"0", width, height,
                                                    hz, true);
  parsec_vdd_detail::WriteModeSlotIfMissingOrCustom(root, L"1", 2388, 1668, 120,
                                                    false);
  parsec_vdd_detail::WriteModeSlotIfMissingOrCustom(root, L"2", width, height,
                                                    60, false);
  RegCloseKey(root);
  return true;
}

inline HANDLE OpenParsecVddHandle() {
  HDEVINFO dev_info = SetupDiGetClassDevsW(
      &parsec_vdd_detail::kParsecVddAdapterGuid, nullptr, nullptr,
      DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (dev_info == INVALID_HANDLE_VALUE) {
    return INVALID_HANDLE_VALUE;
  }

  HANDLE handle = INVALID_HANDLE_VALUE;
  SP_DEVICE_INTERFACE_DATA dev_interface{};
  dev_interface.cbSize = sizeof(dev_interface);
  for (DWORD i = 0; SetupDiEnumDeviceInterfaces(
           dev_info, nullptr, &parsec_vdd_detail::kParsecVddAdapterGuid, i,
           &dev_interface);
       ++i) {
    DWORD detail_size = 0;
    SetupDiGetDeviceInterfaceDetailW(dev_info, &dev_interface, nullptr, 0,
                                     &detail_size, nullptr);
    if (detail_size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
      continue;
    }
    std::vector<BYTE> buffer(detail_size, 0);
    auto* detail =
        reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
    if (!SetupDiGetDeviceInterfaceDetailW(dev_info, &dev_interface, detail,
                                          detail_size, &detail_size, nullptr)) {
      continue;
    }
    handle = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING |
                             FILE_FLAG_OVERLAPPED | FILE_FLAG_WRITE_THROUGH,
                         nullptr);
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
      break;
    }
    handle = INVALID_HANDLE_VALUE;
  }

  SetupDiDestroyDeviceInfoList(dev_info);
  return handle;
}

inline bool ParsecVddIoControl(HANDLE vdd, DWORD code, const void* data,
                               size_t size, DWORD* out_value = nullptr) {
  if (vdd == nullptr || vdd == INVALID_HANDLE_VALUE) {
    return false;
  }
  BYTE in_buffer[32]{};
  if (data != nullptr && size > 0) {
    const size_t copy_bytes = (std::min)(size, sizeof(in_buffer));
    std::copy_n(static_cast<const BYTE*>(data), copy_bytes, in_buffer);
  }
  OVERLAPPED overlapped{};
  overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!overlapped.hEvent) {
    return false;
  }
  DWORD out_buffer = 0;
  DWORD bytes_transferred = 0;
  const BOOL immediate = DeviceIoControl(
      vdd, code, in_buffer, sizeof(in_buffer), &out_buffer, sizeof(out_buffer),
      nullptr, &overlapped);
  bool ok = immediate != FALSE;
  if (!ok && GetLastError() == ERROR_IO_PENDING) {
    ok = GetOverlappedResultEx(vdd, &overlapped, &bytes_transferred, 5000,
                               FALSE) != FALSE;
  } else if (ok) {
    GetOverlappedResultEx(vdd, &overlapped, &bytes_transferred, 0, FALSE);
  }
  CloseHandle(overlapped.hEvent);
  if (ok && out_value) {
    *out_value = out_buffer;
  }
  return ok;
}

inline bool ApplyBestRefreshRateForResolution(const std::wstring& device_name,
                                              int width, int height,
                                              int max_hz = 120,
                                              int* applied_hz = nullptr) {
  if (device_name.empty()) {
    return false;
  }
  DEVMODEW current{};
  current.dmSize = sizeof(current);
  if (!EnumDisplaySettingsW(device_name.c_str(), ENUM_CURRENT_SETTINGS,
                            &current)) {
    return false;
  }

  DEVMODEW best{};
  bool found = false;
  for (DWORD index = 0; index < 4096; ++index) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsExW(device_name.c_str(), index, &mode, 0)) {
      break;
    }
    if (mode.dmBitsPerPel != 32 || (mode.dmDisplayFlags & DM_INTERLACED)) {
      continue;
    }
    if (static_cast<int>(mode.dmPelsWidth) != width ||
        static_cast<int>(mode.dmPelsHeight) != height) {
      continue;
    }
    if (max_hz > 0 && static_cast<int>(mode.dmDisplayFrequency) > max_hz) {
      continue;
    }
    if (!found || mode.dmDisplayFrequency > best.dmDisplayFrequency) {
      best = mode;
      found = true;
    }
  }
  if (!found) {
    if (applied_hz) {
      *applied_hz = static_cast<int>(current.dmDisplayFrequency);
    }
    return false;
  }

  if (best.dmDisplayFrequency == current.dmDisplayFrequency) {
    if (applied_hz) {
      *applied_hz = static_cast<int>(current.dmDisplayFrequency);
    }
    return true;
  }

  best.dmPosition = current.dmPosition;
  best.dmDisplayOrientation = current.dmDisplayOrientation;
  best.dmDisplayFixedOutput = current.dmDisplayFixedOutput;
  best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                  DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY |
                  (current.dmFields & (DM_POSITION | DM_DISPLAYORIENTATION |
                                       DM_DISPLAYFIXEDOUTPUT));
  const LONG res =
      ChangeDisplaySettingsExW(device_name.c_str(), &best, nullptr, 0, nullptr);
  if (res != DISP_CHANGE_SUCCESSFUL) {
    return false;
  }
  if (applied_hz) {
    *applied_hz = static_cast<int>(best.dmDisplayFrequency);
  }
  return true;
}

class ParsecVddSession {
 public:
  ParsecVddSession() = default;
  ~ParsecVddSession() { Stop(); }

  ParsecVddSession(const ParsecVddSession&) = delete;
  ParsecVddSession& operator=(const ParsecVddSession&) = delete;

  bool Start(int width, int height, int preferred_hz = 120,
             std::string* error = nullptr) {
    Stop();
    EnsureParsecVddCustomMode(width, height, preferred_hz);

    HANDLE handle = OpenParsecVddHandle();
    if (handle == INVALID_HANDLE_VALUE) {
      if (error) *error = "parsec_vdd_unavailable";
      return false;
    }

    DWORD version = 0;
    if (ParsecVddIoControl(handle, parsec_vdd_detail::kParsecVddIoctlVersion,
                           nullptr, 0, &version)) {
      LOG_INFO("ParsecVDD: driver version minor={}", version);
    }

    DWORD added_index = 0;
    if (!ParsecVddIoControl(handle, parsec_vdd_detail::kParsecVddIoctlAdd,
                            nullptr, 0, &added_index)) {
      CloseHandle(handle);
      if (error) *error = "parsec_vdd_add_failed";
      return false;
    }
    ParsecVddIoControl(handle, parsec_vdd_detail::kParsecVddIoctlUpdate, nullptr,
                       0);

    HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event) {
      const uint16_t be_index = static_cast<uint16_t>(
          ((added_index & 0xFF) << 8) | ((added_index >> 8) & 0xFF));
      ParsecVddIoControl(handle, parsec_vdd_detail::kParsecVddIoctlRemove,
                         &be_index, sizeof(be_index));
      CloseHandle(handle);
      if (error) *error = "parsec_vdd_event_failed";
      return false;
    }

    handle_ = handle;
    stop_event_ = stop_event;
    display_index_ = static_cast<int>(added_index);
    heartbeat_thread_ = std::thread([this]() {
      while (WaitForSingleObject(stop_event_, 100) == WAIT_TIMEOUT) {
        ParsecVddIoControl(handle_, parsec_vdd_detail::kParsecVddIoctlUpdate,
                           nullptr, 0);
      }
    });
    return true;
  }

  void Stop() {
    if (stop_event_) {
      SetEvent(stop_event_);
    }
    if (heartbeat_thread_.joinable()) {
      heartbeat_thread_.join();
    }
    if (handle_ != INVALID_HANDLE_VALUE && display_index_ >= 0) {
      const uint16_t idx = static_cast<uint16_t>(display_index_);
      const uint16_t be_index =
          static_cast<uint16_t>(((idx & 0xFF) << 8) | ((idx >> 8) & 0xFF));
      ParsecVddIoControl(handle_, parsec_vdd_detail::kParsecVddIoctlRemove,
                         &be_index, sizeof(be_index));
      ParsecVddIoControl(handle_, parsec_vdd_detail::kParsecVddIoctlUpdate,
                         nullptr, 0);
    }
    if (stop_event_) {
      CloseHandle(stop_event_);
      stop_event_ = nullptr;
    }
    if (handle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
    }
    display_index_ = -1;
  }

  bool Active() const { return handle_ != INVALID_HANDLE_VALUE; }

 private:
  HANDLE handle_ = INVALID_HANDLE_VALUE;
  HANDLE stop_event_ = nullptr;
  int display_index_ = -1;
  std::thread heartbeat_thread_;
};

}  // namespace crossdesk

#endif  // CROSSDESK_PARSEC_VDD_WIN_H_

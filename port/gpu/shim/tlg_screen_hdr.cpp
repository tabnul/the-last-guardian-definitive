// SPDX-License-Identifier: GPL-2.0-or-later
#include "tlg_screen_hdr.h"
#ifdef _WIN32
#include <cwchar>
#include <vector>
#include <windows.h>

namespace {
// DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 (Windows 11 24H2), spelled out: older SDK headers do not have it
struct ColorInfo2 {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value, encoding, bits, mode; ///< mode: 0 SDR, 1 wide colour (SDR with colour management), 2 HDR
};
struct ColorInfo {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value, encoding, bits; ///< value: bit 0 supported, bit 1 advanced colour on, bit 2 wide colour enforced (= on, but not HDR)
};
constexpr int GetColorInfo = 9, GetColorInfo2 = 15;

template <typename T>
bool Ask(T& info, int type, const LUID& adapter, UINT32 id) {
    info = {};
    info.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(type);
    info.header.size = sizeof(T);
    info.header.adapterId = adapter;
    info.header.id = id;
    return DisplayConfigGetDeviceInfo(&info.header) == ERROR_SUCCESS;
}
} // namespace

int TlgScreenHdr(void* window_handle) {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    if (window_handle == nullptr || !GetMonitorInfoW(MonitorFromWindow(static_cast<HWND>(window_handle), MONITOR_DEFAULTTONEAREST), &monitor)) {
        return -1;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 4 && result == ERROR_INSUFFICIENT_BUFFER; ++attempt) { // (a screen may be plugged in between the two calls)
        UINT32 path_count = 0, mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
            return -1;
        }
        paths.resize(path_count), modes.resize(mode_count);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
        paths.resize(result == ERROR_SUCCESS ? path_count : 0);
    }
    int answer = -1;
    for (const auto& path : paths) { // a screen shown twice (duplicated) has two paths: HDR only when all of them are
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        if (!Ask(name, DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, path.sourceInfo.adapterId, path.sourceInfo.id) ||
            std::wcscmp(name.viewGdiDeviceName, monitor.szDevice) != 0) {
            continue;
        }
        int hdr = -1;
        if (ColorInfo2 now; Ask(now, GetColorInfo2, path.targetInfo.adapterId, path.targetInfo.id)) {
            hdr = now.mode == 2 ? 1 : 0;
        } else if (ColorInfo before; Ask(before, GetColorInfo, path.targetInfo.adapterId, path.targetInfo.id)) {
            hdr = (before.value & 2) != 0 && (before.value & 4) == 0 ? 1 : 0;
        }
        if (hdr >= 0) {
            answer = answer < 0 ? hdr : answer & hdr;
        }
    }
    return answer;
}
#else
int TlgScreenHdr(void*) {
    return -1;
}
#endif

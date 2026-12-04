// SPDX-License-Identifier: MS-PL
#pragma once

#include <devpropdef.h>

#include "mode_state.h"

namespace lumaidd::driver {

// Device identity a creator passes to SwDeviceCreate (see docs/device-creation.md).
// The hardware ID must also match LumaIddDriver.inf. The embedded NUL plus the
// implicit terminator form the double-NUL-terminated list SwDeviceCreate uses.
inline constexpr wchar_t kHardwareIds[] = L"LumaIddDriver\\VirtualDisplay\0";
inline constexpr wchar_t kEnumeratorName[] = L"LumaIddDriver";
inline constexpr wchar_t kInstanceId[] = L"VirtualDisplay";
inline constexpr wchar_t kDeviceDescription[] = L"LumaIddDriver Virtual Display";

// Stable container reported by IddCx for this driver's single virtual monitor.
inline constexpr GUID kMonitorContainerId{
    0x35037349, 0x559b, 0x4197, {0xb0, 0x12, 0x64, 0xd7, 0x8a, 0x64, 0x7c, 0x57}};
inline constexpr unsigned kRefreshHz = 60;

// Creation-time device properties, not a runtime control channel. Both are
// DEVPROP_TYPE_UINT32 and required: the width and height in pixels of the
// device's only mode (unrotated, kRefreshHz), within IsSupportedModeSize.
// The driver reads them once at D0Entry; a missing, malformed or unsupported
// value fails the device start without exposing any mode. A different size
// needs a new device.
inline constexpr DEVPROPKEY kModeWidthKey{
    {0xe762bf3e, 0x8ac4, 0x4512, {0xa1, 0xfa, 0x07, 0x24, 0x38, 0x8d, 0x50, 0xf6}}, 2};
inline constexpr DEVPROPKEY kModeHeightKey{
    {0xe762bf3e, 0x8ac4, 0x4512, {0xa1, 0xfa, 0x07, 0x24, 0x38, 0x8d, 0x50, 0xf6}}, 3};

} // namespace lumaidd::driver

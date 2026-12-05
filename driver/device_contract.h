// SPDX-License-Identifier: MS-PL
#pragma once

#include <devpropdef.h>

#include "lumaidd/protocol/device_contract.h"
#include "mode_state.h"

namespace lumaidd::driver {

// Device identity a creator passes to SwDeviceCreate; see
// lumaidd/protocol/device_contract.h and docs/device-creation.md.
inline constexpr const wchar_t* kDeviceDescription = protocol::kDeviceDescription;
inline constexpr unsigned kRefreshHz = protocol::kRefreshHz;

constexpr DEVPROPKEY MakePropertyKey(std::uint32_t pid) noexcept
{
    const auto& s = protocol::kPropertySet;
    return DEVPROPKEY{{s.data1, s.data2, s.data3,
        {s.data4[0], s.data4[1], s.data4[2], s.data4[3], s.data4[4], s.data4[5], s.data4[6], s.data4[7]}}, pid};
}

// Creation-time device properties, not a runtime control channel. Width and
// height are DEVPROP_TYPE_UINT32 and required: the size in pixels of the
// device's only mode (unrotated, kRefreshHz), within IsSupportedModeSize. The
// monitor name is an optional DEVPROP_TYPE_STRING (printable ASCII, at most
// 13 characters). The physical size is an optional pair of DEVPROP_TYPE_UINT32
// in millimeters (protocol::IsValidPhysicalSize). The driver reads them once
// at D0Entry; a missing, malformed or unsupported value fails the device start
// without exposing any mode. A different size needs a new device.
inline constexpr DEVPROPKEY kModeWidthKey = MakePropertyKey(protocol::kModeWidthPid);
inline constexpr DEVPROPKEY kModeHeightKey = MakePropertyKey(protocol::kModeHeightPid);
inline constexpr DEVPROPKEY kMonitorNameKey = MakePropertyKey(protocol::kMonitorNamePid);
inline constexpr DEVPROPKEY kPhysicalWidthKey = MakePropertyKey(protocol::kPhysicalWidthPid);
inline constexpr DEVPROPKEY kPhysicalHeightKey = MakePropertyKey(protocol::kPhysicalHeightPid);

} // namespace lumaidd::driver

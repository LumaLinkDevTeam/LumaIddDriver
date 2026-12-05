// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#pragma once

// Monitor descriptions (EDID 1.4, or DisplayID 2.0 followed by EDID) that the
// driver generates for its virtual monitor, and the parser that reads the
// mode back in EvtIddCxParseMonitorDescription. Standard library only, so it
// can be unit tested without the WDK.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "mode_state.h"

namespace lumaidd::driver {

// Matches IDDCX_MONITOR_DESCRIPTION_TYPE_EDID and _DISPLAYID_AND_EDID.
enum class DescriptionKind : std::uint32_t { Edid = 1, DisplayIdAndEdid = 2 };

inline constexpr std::size_t kEdidBytes = 128;
// DisplayID section: 4 header + product block (3 + 12 + 13) + display
// parameters block (3 + 29) + timing block (3 + 20) + checksum.
inline constexpr std::size_t kMaxDisplayIdBytes = 4 + 3 + 12 + 13 + 3 + 29 + 3 + 20 + 1;
inline constexpr std::size_t kMaxDescriptionBytes = kMaxDisplayIdBytes + kEdidBytes;

// Three-letter PNP manufacturer ID written into the EDID. "LID" was not
// assigned in the UEFI PNP ID registry when it was chosen.
inline constexpr char kManufacturerId[] = "LID";
inline constexpr std::uint16_t kProductCode = 0x0001;

// Physical image size in millimeters.
struct PhysicalSize {
    std::uint32_t widthMm = 0;
    std::uint32_t heightMm = 0;
};

struct MonitorDescription {
    DescriptionKind kind = DescriptionKind::Edid;
    std::array<std::uint8_t, kMaxDescriptionBytes> bytes{};
    std::size_t size = 0;
};

// True if a single EDID detailed timing descriptor can describe the mode at
// kRefreshHz (each side at most 4095 pixels, pixel clock at most 655.35 MHz).
bool FitsEdidTiming(ModeSize mode) noexcept;

// Physical size of a 96 DPI panel with the mode's pixels, used when the
// creator sets none.
PhysicalSize DefaultPhysicalSize(ModeSize mode) noexcept;

// Builds the description of a monitor with exactly one mode. Uses EDID alone
// when FitsEdidTiming, otherwise DisplayID 2.0 (with the mode) followed by an
// EDID that carries the identity and a legacy timing: the mode at a lower
// refresh rate, scaled down if a side exceeds 4095 pixels. name must satisfy
// protocol::IsValidMonitorName; both physical sides must be non-zero. Returns
// false on invalid input.
bool BuildMonitorDescription(ModeSize mode, PhysicalSize physical, std::string_view name, std::uint32_t serial,
                             MonitorDescription& description) noexcept;
// Same, with DefaultPhysicalSize(mode).
bool BuildMonitorDescription(ModeSize mode, std::string_view name, std::uint32_t serial,
                             MonitorDescription& description) noexcept;

// Reads the mode from a description built by BuildMonitorDescription.
// Returns {} if the description is malformed or carries no supported mode.
ModeSize ParseMonitorDescription(DescriptionKind kind, std::span<const std::uint8_t> bytes) noexcept;

// Stable values derived from a device instance ID, so the same instance is
// recognized as the same monitor and different instances are different
// monitors. Case-insensitive for ASCII.
std::uint32_t MonitorSerialNumber(std::wstring_view instanceId) noexcept;
std::array<std::uint8_t, 16> MonitorContainerBytes(std::wstring_view instanceId) noexcept;

} // namespace lumaidd::driver

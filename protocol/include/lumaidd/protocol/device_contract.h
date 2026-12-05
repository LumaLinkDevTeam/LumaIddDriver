// SPDX-License-Identifier: MS-PL
#pragma once

// Identity and creation-time properties of a LumaIddDriver software device,
// shared by the driver and by device creators. See docs/device-creation.md.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lumaidd::protocol {

// SwDeviceCreate arguments. The hardware ID must also match LumaIddDriver.inf.
inline constexpr wchar_t kEnumeratorName[] = L"LumaIddDriver";
inline constexpr wchar_t kHardwareId[] = L"LumaIddDriver\\VirtualDisplay";
inline constexpr wchar_t kParentDeviceId[] = L"HTREE\\ROOT\\0";
inline constexpr wchar_t kDefaultInstanceName[] = L"VirtualDisplay";
inline constexpr wchar_t kDeviceDescription[] = L"LumaIddDriver Virtual Display";

// Every mode is progressive at this refresh rate.
inline constexpr std::uint32_t kRefreshHz = 60;

// Instance name: the last part of the device instance ID
// (SWD\LUMAIDDDRIVER\<name>). Letters, digits, '-' and '_' only.
inline constexpr std::size_t kMaxInstanceNameChars = 32;

constexpr bool IsValidInstanceName(std::wstring_view name) noexcept
{
    if (name.empty() || name.size() > kMaxInstanceNameChars) return false;
    for (const wchar_t c : name) {
        const bool ok = (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
            c == L'-' || c == L'_';
        if (!ok) return false;
    }
    return true;
}

// Monitor name shown by Windows (the EDID display product name). Printable
// ASCII, at most 13 characters.
inline constexpr std::size_t kMaxMonitorNameChars = 13;
inline constexpr char kDefaultMonitorName[] = "LumaIdd";

template <class Char>
constexpr bool IsValidMonitorName(std::basic_string_view<Char> name) noexcept
{
    if (name.empty() || name.size() > kMaxMonitorNameChars) return false;
    for (const Char c : name) {
        if (c < 0x20 || c > 0x7e) return false;
    }
    return true;
}

// Physical image size in millimeters, from which Windows derives the DPI and
// the recommended scaling. Optional: both sides or neither, each 1..4095 (the
// EDID limit). Without it the size of a 96 DPI panel is reported: 100% for
// typical monitor sizes, but Windows treats a large panel (high resolutions,
// above about 32 inches diagonal) like a TV and recommends more.
inline constexpr std::uint32_t kMaxPhysicalSideMm = 4095;

constexpr bool IsValidPhysicalSize(std::uint32_t widthMm, std::uint32_t heightMm) noexcept
{
    return widthMm >= 1 && widthMm <= kMaxPhysicalSideMm && heightMm >= 1 && heightMm <= kMaxPhysicalSideMm;
}

// Device property set {E762BF3E-8AC4-4512-A1FA-0724388D50F6}, stored with
// DEVPROP_STORE_SYSTEM at device creation.
struct PropertySetId {
    std::uint32_t data1;
    std::uint16_t data2;
    std::uint16_t data3;
    std::uint8_t data4[8];
};
inline constexpr PropertySetId kPropertySet{
    0xe762bf3e, 0x8ac4, 0x4512, {0xa1, 0xfa, 0x07, 0x24, 0x38, 0x8d, 0x50, 0xf6}};
inline constexpr std::uint32_t kModeWidthPid = 2;   // DEVPROP_TYPE_UINT32, required
inline constexpr std::uint32_t kModeHeightPid = 3;  // DEVPROP_TYPE_UINT32, required
inline constexpr std::uint32_t kMonitorNamePid = 4; // DEVPROP_TYPE_STRING, optional
inline constexpr std::uint32_t kPhysicalWidthPid = 5;  // DEVPROP_TYPE_UINT32 (mm), optional with pid 6
inline constexpr std::uint32_t kPhysicalHeightPid = 6; // DEVPROP_TYPE_UINT32 (mm), optional with pid 5

} // namespace lumaidd::protocol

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

} // namespace lumaidd::protocol

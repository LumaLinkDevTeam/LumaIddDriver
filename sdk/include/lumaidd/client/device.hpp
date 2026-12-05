// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#pragma once

// Creates and removes LumaIddDriver virtual displays (software devices). The
// caller must be elevated (administrator) or run as a service; otherwise
// creation fails with DeviceStatus::AccessDenied. See docs/device-creation.md.

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace lumaidd::client {

enum class DeviceStatus {
    Ok,
    InvalidArgument, // Bad instance name, size, monitor name or physical size.
    AccessDenied,    // The caller is not elevated.
    Timeout,         // Windows did not finish creating the device in time.
    SystemError,     // See hr.
};
struct DeviceResult {
    DeviceStatus status{};
    HRESULT hr{};
};

struct VirtualDisplayConfig {
    // Last part of the device instance ID; letters, digits, '-' and '_', at
    // most 32 characters. Empty uses "VirtualDisplay".
    std::wstring_view instanceName;
    // The monitor's only mode; each side 1..16384 pixels, 60 Hz.
    std::uint32_t width{}, height{};
    // Name shown in Windows display settings; printable ASCII, at most 13
    // characters. Empty uses "LumaIdd".
    std::string_view monitorName;
    // Physical image size in millimeters, each 1..4095; Windows derives the
    // DPI and the recommended scaling from it. Both 0 reports a 96 DPI panel;
    // see docs/device-creation.md.
    std::uint32_t physicalWidthMm{}, physicalHeightMm{};
    // false: the device is removed when the VirtualDisplay is destroyed or the
    // process exits. true: the device stays after that, until
    // RemoveVirtualDisplay.
    bool persistent{};
    std::chrono::milliseconds timeout{10000};
};

// A created software device. Destroying it removes the device unless it was
// created persistent.
class VirtualDisplay final {
public:
    ~VirtualDisplay();
    VirtualDisplay(const VirtualDisplay&) = delete;
    VirtualDisplay& operator=(const VirtualDisplay&) = delete;

    static DeviceResult Create(const VirtualDisplayConfig& config, std::unique_ptr<VirtualDisplay>& display) noexcept;

    // Full device instance ID, e.g. SWD\LumaIddDriver\VirtualDisplay. Pass it to
    // FrameClient::Connect and the display helpers.
    const std::wstring& InstanceId() const noexcept { return m_instanceId; }
    bool Persistent() const noexcept { return m_persistent; }

private:
    VirtualDisplay() = default;
    void* m_handle{}; // HSWDEVICE
    std::wstring m_instanceId;
    bool m_persistent{};
};

// Removes a virtual display created as persistent (or still owned by another
// process) by its instance name. Requires elevation.
DeviceResult RemoveVirtualDisplay(std::wstring_view instanceName,
                                  std::chrono::milliseconds timeout = std::chrono::milliseconds{10000}) noexcept;

// Full device instance ID for an instance name (empty: the default name).
std::wstring VirtualDisplayInstanceId(std::wstring_view instanceName);

} // namespace lumaidd::client

// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#include "lumaidd/client/device.hpp"

#include "lumaidd/protocol/device_contract.h"
#include "lumaidd/protocol/frame_contract.h"

#include <cfgmgr32.h>
#include <devpropdef.h>
#include <swdevice.h>

#include <mutex>
#include <new>

namespace lumaidd::client {
namespace {

DEVPROPKEY PropertyKey(std::uint32_t pid) noexcept
{
    const auto& s = protocol::kPropertySet;
    DEVPROPKEY key{};
    key.fmtid.Data1 = s.data1;
    key.fmtid.Data2 = s.data2;
    key.fmtid.Data3 = s.data3;
    for (int i = 0; i < 8; ++i) key.fmtid.Data4[i] = s.data4[i];
    key.pid = pid;
    return key;
}

DEVPROPERTY Property(const DEVPROPKEY& key, DEVPROPTYPE type, void* buffer, ULONG size) noexcept
{
    DEVPROPERTY property{};
    property.CompKey.Key = key;
    property.CompKey.Store = DEVPROP_STORE_SYSTEM;
    property.Type = type;
    property.BufferSize = size;
    property.Buffer = buffer;
    return property;
}

std::wstring_view NameOrDefault(std::wstring_view name) noexcept
{
    return name.empty() ? std::wstring_view{protocol::kDefaultInstanceName} : name;
}

// Completion state shared with the SwDeviceCreate callback. It is heap
// allocated: after a timeout the callback may still run, so the state is then
// intentionally left allocated (a few hundred bytes) instead of being freed
// under it.
struct Creation {
    HANDLE done{};
    std::mutex lock;
    HRESULT result{E_PENDING};
    std::wstring instanceId;
    ~Creation() { if (done) CloseHandle(done); }
};

void CALLBACK OnCreated(HSWDEVICE, HRESULT result, PVOID context, PCWSTR instanceId)
{
    auto* creation = static_cast<Creation*>(context);
    {
        std::lock_guard guard(creation->lock);
        creation->result = result;
        try {
            if (SUCCEEDED(result) && instanceId) creation->instanceId = instanceId;
        } catch (...) {
            creation->result = E_OUTOFMEMORY;
        }
    }
    SetEvent(creation->done);
}

DeviceResult Classify(HRESULT hr) noexcept
{
    if (SUCCEEDED(hr)) return {DeviceStatus::Ok, hr};
    if (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
        return {DeviceStatus::AccessDenied, hr};
    }
    if (hr == E_INVALIDARG) return {DeviceStatus::InvalidArgument, hr};
    return {DeviceStatus::SystemError, hr};
}

// Creates (or reclaims) the software device. Width/height are omitted when
// properties is empty, which is enough to reclaim an existing device.
DeviceResult CreateDevice(std::wstring_view instanceName, DEVPROPERTY* properties, ULONG propertyCount,
                          std::chrono::milliseconds timeout, HSWDEVICE& device, std::wstring& instanceId) noexcept
{
    device = nullptr;
    std::wstring name;
    try {
        name.assign(instanceName);
    } catch (...) {
        return {DeviceStatus::SystemError, E_OUTOFMEMORY};
    }
    auto* creation = new (std::nothrow) Creation;
    if (!creation) return {DeviceStatus::SystemError, E_OUTOFMEMORY};
    creation->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!creation->done) {
        const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        delete creation;
        return {DeviceStatus::SystemError, hr};
    }

    SW_DEVICE_CREATE_INFO info{};
    info.cbSize = sizeof(info);
    info.pszInstanceId = name.c_str();
    // Double-NUL-terminated list: the literal's implicit NUL ends the list.
    static constexpr wchar_t kHardwareIds[] = L"LumaIddDriver\\VirtualDisplay\0";
    static_assert(std::wstring_view{kHardwareIds} == protocol::kHardwareId);
    info.pszzHardwareIds = kHardwareIds;
    info.pszDeviceDescription = protocol::kDeviceDescription;
    info.CapabilityFlags = SWDeviceCapabilitiesRemovable | SWDeviceCapabilitiesSilentInstall |
        SWDeviceCapabilitiesDriverRequired;
    const HRESULT created = SwDeviceCreate(protocol::kEnumeratorName, protocol::kParentDeviceId, &info,
        propertyCount, properties, OnCreated, creation, &device);
    if (FAILED(created)) {
        device = nullptr;
        delete creation; // No callback is made when SwDeviceCreate fails.
        return Classify(created);
    }

    const auto ms = timeout.count() < 0 ? 0 : timeout.count() > 0x7fffffff ? 0x7fffffff : timeout.count();
    const DWORD wait = WaitForSingleObject(creation->done, static_cast<DWORD>(ms));
    if (wait != WAIT_OBJECT_0) {
        SwDeviceClose(device);
        device = nullptr;
        // The state is deliberately not freed; see Creation.
        return {wait == WAIT_TIMEOUT ? DeviceStatus::Timeout : DeviceStatus::SystemError,
                wait == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : HRESULT_FROM_WIN32(GetLastError())};
    }
    HRESULT result;
    {
        std::lock_guard guard(creation->lock);
        result = creation->result;
        try {
            instanceId = std::move(creation->instanceId);
        } catch (...) {
            result = E_OUTOFMEMORY;
        }
    }
    delete creation;
    if (FAILED(result)) {
        SwDeviceClose(device);
        device = nullptr;
        return Classify(result);
    }
    return {DeviceStatus::Ok, S_OK};
}

} // namespace

std::wstring VirtualDisplayInstanceId(std::wstring_view instanceName)
{
    std::wstring id = L"SWD\\";
    id += protocol::kEnumeratorName;
    id += L'\\';
    id += NameOrDefault(instanceName);
    return id;
}

VirtualDisplay::~VirtualDisplay()
{
    if (m_handle) SwDeviceClose(static_cast<HSWDEVICE>(m_handle));
}

DeviceResult VirtualDisplay::Create(const VirtualDisplayConfig& config, std::unique_ptr<VirtualDisplay>& display) noexcept
{
    display.reset();
    const std::wstring_view instanceName = NameOrDefault(config.instanceName);
    const std::string_view monitorName =
        config.monitorName.empty() ? std::string_view{protocol::kDefaultMonitorName} : config.monitorName;
    const bool hasPhysicalSize = config.physicalWidthMm != 0 || config.physicalHeightMm != 0;
    if (!protocol::IsValidInstanceName(instanceName) || !protocol::IsValidModeSize(config.width, config.height) ||
        !protocol::IsValidMonitorName(monitorName) ||
        (hasPhysicalSize && !protocol::IsValidPhysicalSize(config.physicalWidthMm, config.physicalHeightMm))) {
        return {DeviceStatus::InvalidArgument, E_INVALIDARG};
    }

    ULONG width = config.width;
    ULONG height = config.height;
    wchar_t name[protocol::kMaxMonitorNameChars + 1]{};
    for (std::size_t i = 0; i < monitorName.size(); ++i) name[i] = static_cast<wchar_t>(monitorName[i]);
    const auto nameBytes = static_cast<ULONG>((monitorName.size() + 1) * sizeof(wchar_t));
    ULONG physicalWidth = config.physicalWidthMm;
    ULONG physicalHeight = config.physicalHeightMm;
    DEVPROPERTY properties[]{
        Property(PropertyKey(protocol::kModeWidthPid), DEVPROP_TYPE_UINT32, &width, sizeof(width)),
        Property(PropertyKey(protocol::kModeHeightPid), DEVPROP_TYPE_UINT32, &height, sizeof(height)),
        Property(PropertyKey(protocol::kMonitorNamePid), DEVPROP_TYPE_STRING, name, nameBytes),
        Property(PropertyKey(protocol::kPhysicalWidthPid), DEVPROP_TYPE_UINT32, &physicalWidth, sizeof(physicalWidth)),
        Property(PropertyKey(protocol::kPhysicalHeightPid), DEVPROP_TYPE_UINT32, &physicalHeight,
                 sizeof(physicalHeight)),
    };
    // Without a physical size the driver reports a 96 DPI panel.
    const ULONG propertyCount = static_cast<ULONG>(std::size(properties)) - (hasPhysicalSize ? 0 : 2);

    auto created = std::unique_ptr<VirtualDisplay>(new (std::nothrow) VirtualDisplay);
    if (!created) return {DeviceStatus::SystemError, E_OUTOFMEMORY};
    HSWDEVICE device = nullptr;
    const DeviceResult result = CreateDevice(instanceName, properties, propertyCount,
        config.timeout, device, created->m_instanceId);
    if (result.status != DeviceStatus::Ok) return result;
    created->m_handle = device;
    if (config.persistent) {
        const HRESULT hr = SwDeviceSetLifetime(device, SWDeviceLifetimeParentPresent);
        if (FAILED(hr)) return Classify(hr); // The destructor removes the device.
        created->m_persistent = true;
    }
    display = std::move(created);
    return result;
}

DeviceResult RemoveVirtualDisplay(std::wstring_view instanceName, std::chrono::milliseconds timeout) noexcept
{
    instanceName = NameOrDefault(instanceName);
    if (!protocol::IsValidInstanceName(instanceName)) return {DeviceStatus::InvalidArgument, E_INVALIDARG};
    // Reclaim the device, switch it back to handle lifetime and close the
    // handle, which removes it.
    HSWDEVICE device = nullptr;
    std::wstring instanceId;
    const DeviceResult result = CreateDevice(instanceName, nullptr, 0, timeout, device, instanceId);
    if (result.status != DeviceStatus::Ok) return result;
    const HRESULT hr = SwDeviceSetLifetime(device, SWDeviceLifetimeHandle);
    SwDeviceClose(device);
    return Classify(hr);
}

} // namespace lumaidd::client

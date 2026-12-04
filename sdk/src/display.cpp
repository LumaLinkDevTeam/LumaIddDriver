// Copyright (c) Microsoft Corporation
// Adapted from the Indirect Display Driver Sample. SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#include "lumaidd/client/display.hpp"

#include <initguid.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <setupapi.h>

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <new>
#include <vector>

#include "lumaidd/protocol/device_contract.h"

namespace lumaidd::client {

using lumaidd::protocol::kRefreshHz;

bool Is60Hz(DISPLAYCONFIG_RATIONAL rate) noexcept
{
    return rate.Denominator != 0 && rate.Numerator == static_cast<UINT64>(kRefreshHz) * rate.Denominator;
}

bool MatchesDisplayMode(UINT width, UINT height, const DISPLAYCONFIG_SOURCE_MODE& source,
                        const DISPLAYCONFIG_PATH_TARGET_INFO& target,
                        const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& signal) noexcept
{
    return source.width == width && source.height == height && target.rotation == DISPLAYCONFIG_ROTATION_IDENTITY &&
        signal.activeSize.cx == width && signal.activeSize.cy == height &&
        Is60Hz(target.refreshRate) && Is60Hz(signal.vSyncFreq);
}

namespace {
using Clock = detail::SelectionClock;
using detail::OwnershipProbe;
constexpr auto kModeTimeout = std::chrono::seconds(10);
constexpr auto kModePoll = std::chrono::milliseconds(100);

SelectionResult Wait(HANDLE stop, DWORD ms) noexcept
{
    const DWORD wait = WaitForSingleObject(stop, ms);
    if (wait == WAIT_TIMEOUT) return {};
    if (wait == WAIT_OBJECT_0) return {SelectionCode::Cancelled, ERROR_CANCELLED};
    return {SelectionCode::WaitFailed, static_cast<LONG>(GetLastError())};
}

SelectionResult Check(HANDLE stop, SelectionGuard* guard) noexcept
{
    if (const auto r = Wait(stop, 0); r.code != SelectionCode::Ok) return r;
    const HRESULT hr = guard ? guard->Check() : S_OK;
    return FAILED(hr) ? SelectionResult{SelectionCode::LeaseLost, hr} : SelectionResult{};
}

struct Budget {
    HANDLE stop;
    Clock::time_point deadline;

    SelectionResult Poll() const noexcept
    {
        if (const auto r = Wait(stop, 0); r.code != SelectionCode::Ok) return r;
        if (Clock::now() >= deadline) return {SelectionCode::SelectionTimeout, ERROR_TIMEOUT};
        return {};
    }
};

bool Interrupted(OwnershipProbe probe) noexcept
{
    return probe.result.code != SelectionCode::Ok && probe.result.code != SelectionCode::QueryFailed;
}

OwnershipProbe LookupFailed(LONG error) noexcept { return {{SelectionCode::QueryFailed, error}}; }

// Container IDs are shared by every instance of this driver. Prove ownership
// by walking the complete PnP parent chain instead; monitor and adapter nodes
// have different instance IDs and need not be separated by a fixed depth.
constexpr DWORD kMaxPnpDepth = 64; // Defensive cycle bound, not a topology assumption.
OwnershipProbe MatchInstanceTree(HDEVINFO devices, PCWSTR devicePath, std::wstring_view expectedId,
                                 const Budget& budget)
{
    if (!devicePath || !*devicePath) return {}; // No interface exposed on this route.
    if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return {r};
    SP_DEVICE_INTERFACE_DATA interfaceData{};
    interfaceData.cbSize = sizeof(interfaceData);
    if (!SetupDiOpenDeviceInterfaceW(devices, devicePath, 0, &interfaceData)) return LookupFailed(static_cast<LONG>(GetLastError()));
    if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return {r};
    SP_DEVINFO_DATA deviceData{};
    deviceData.cbSize = sizeof(deviceData);
    DWORD required = 0;
    // A size-only query also returns the devnode associated with the interface.
    if (!SetupDiGetDeviceInterfaceDetailW(devices, &interfaceData, nullptr, 0, &required, &deviceData)) {
        const LONG error = static_cast<LONG>(GetLastError());
        if (error != ERROR_INSUFFICIENT_BUFFER) return LookupFailed(error);
    }
    for (DWORD depth = 0; depth < kMaxPnpDepth; ++depth) {
        if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return {r};
        wchar_t currentId[MAX_DEVICE_ID_LEN + 1]{};
        required = 0;
        if (!SetupDiGetDeviceInstanceIdW(devices, &deviceData, currentId,
                static_cast<DWORD>(ARRAYSIZE(currentId)), &required)) return LookupFailed(static_cast<LONG>(GetLastError()));
        if (required < 2 || required > ARRAYSIZE(currentId) ||
            ::wcsnlen(currentId, required) != required - 1) return LookupFailed(ERROR_INVALID_DATA);
        if (expectedId.size() == required - 1 && _wcsnicmp(currentId, expectedId.data(), expectedId.size()) == 0)
            return {{}, true};

        if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return {r};
        wchar_t parentId[MAX_DEVICE_ID_LEN + 1]{};
        DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
        required = 0;
        if (!SetupDiGetDevicePropertyW(devices, &deviceData, &DEVPKEY_Device_Parent, &type,
                reinterpret_cast<PBYTE>(parentId), sizeof(parentId), &required, 0)) {
            const LONG error = static_cast<LONG>(GetLastError());
            // Missing parent property is the normal end of an unrelated ancestry.
            return error == ERROR_NOT_FOUND ? OwnershipProbe{} : LookupFailed(error);
        }
        if (type != DEVPROP_TYPE_STRING || required < 2 * sizeof(wchar_t) ||
            required > sizeof(parentId) || required % sizeof(wchar_t) != 0) return LookupFailed(ERROR_INVALID_DATA);
        const size_t parentLength = required / sizeof(wchar_t);
        if (::wcsnlen(parentId, parentLength) != parentLength - 1) return LookupFailed(ERROR_INVALID_DATA);
        if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return {r};
        SP_DEVINFO_DATA parentData{};
        parentData.cbSize = sizeof(parentData);
        if (!SetupDiOpenDeviceInfoW(devices, parentId, nullptr, 0, &parentData)) return LookupFailed(static_cast<LONG>(GetLastError()));
        deviceData = parentData;
    }
    return LookupFailed(ERROR_INVALID_DATA); // Cycle/depth bound, not a completed ancestry.
}

OwnershipProbe MatchInstancePath(HDEVINFO devices, const DISPLAYCONFIG_PATH_INFO& path,
                                 std::wstring_view instanceId, const Budget& budget)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
    target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target),
        path.targetInfo.adapterId, path.targetInfo.id};
    LONG status = DisplayConfigGetDeviceInfo(&target.header);
    const auto monitor = status == ERROR_SUCCESS ? MatchInstanceTree(devices, target.monitorDevicePath, instanceId, budget)
                                                 : LookupFailed(status);
    if (monitor.matched || Interrupted(monitor)) return monitor;

    // Some CCD targets do not expose a usable monitor interface. The display
    // adapter interface is an independent route to the same PnP ancestry.
    if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return {r};
    DISPLAYCONFIG_ADAPTER_NAME adapter{};
    adapter.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof(adapter),
        path.targetInfo.adapterId, path.targetInfo.id};
    status = DisplayConfigGetDeviceInfo(&adapter.header);
    const auto fallback = status == ERROR_SUCCESS ? MatchInstanceTree(devices, adapter.adapterDevicePath, instanceId, budget)
                                                  : LookupFailed(status);
    return detail::CombineOwnership(monitor, fallback);
}

bool SameAdapter(LUID left, LUID right)
{
    return left.LowPart == right.LowPart && left.HighPart == right.HighPart;
}

const DISPLAYCONFIG_MODE_INFO* ModeInfo(const std::vector<DISPLAYCONFIG_MODE_INFO>& modes,
    UINT32 index, DISPLAYCONFIG_MODE_INFO_TYPE type, LUID adapter, UINT32 id)
{
    if (index >= modes.size()) return nullptr;
    const auto& mode = modes[index];
    return mode.infoType == type && SameAdapter(mode.adapterId, adapter) && mode.id == id ? &mode : nullptr;
}

struct ActiveDisplay {
    bool found = false;
    bool matches = false;
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
    // Discovery retries an ownership/source lookup while the topology settles.
    // Keep retry policy separate from the raw error returned by the query.
    bool retryableLookup = false;
};

// sourceWhenMatching: a rotation writes even to a matching mode, so it always
// needs the GDI source name and the clone isolation check below.
SelectionResult ReadActiveDisplay(std::wstring_view instanceId, UINT width, UINT height,
                                  bool needSource, ActiveDisplay& display, const Budget& budget,
                                  bool sourceWhenMatching = false) try
{
    constexpr UINT32 flags = QDC_ONLY_ACTIVE_PATHS;
    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return r;
    LONG status = GetDisplayConfigBufferSizes(flags, &pathCount, &modeCount);
    if (status != ERROR_SUCCESS) return {SelectionCode::QueryFailed, status};
    if (pathCount == 0) return {};
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return r;
    status = QueryDisplayConfig(flags, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
    if (status != ERROR_SUCCESS) return {SelectionCode::QueryFailed, status};
    paths.resize(pathCount);
    modes.resize(modeCount);

    if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return r;
    struct DeviceSet {
        const HDEVINFO handle = SetupDiCreateDeviceInfoList(nullptr, nullptr);
        ~DeviceSet() { if (handle != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(handle); }
    } devices;
    if (devices.handle == INVALID_HANDLE_VALUE) return {SelectionCode::QueryFailed, static_cast<LONG>(GetLastError())};
    const DISPLAYCONFIG_PATH_INFO* selected = nullptr;
    OwnershipProbe misses;
    for (const auto& path : paths) {
        if (!path.targetInfo.targetAvailable) continue;
        if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return r;
        const auto probe = MatchInstancePath(devices.handle, path, instanceId, budget);
        if (Interrupted(probe)) return probe.result;
        if (probe.matched) {
            if (selected) return {SelectionCode::AmbiguousPath, ERROR_INVALID_DATA};
            selected = &path;
        } else {
            misses = detail::CombineOwnership(misses, probe);
        }
    }
    if (!selected) {
        // Discovery may still be converging. Retry both misses and failed lookups,
        // but keep the latter's original diagnostic for revalidation or expiry.
        display.retryableLookup = misses.result.code == SelectionCode::QueryFailed;
        return misses.result;
    }
    display.found = true;
    const auto& source = selected->sourceInfo;
    const auto& target = selected->targetInfo;
    const auto* sourceMode = ModeInfo(modes, source.modeInfoIdx, DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE,
        source.adapterId, source.id);
    const auto* targetMode = ModeInfo(modes, target.modeInfoIdx, DISPLAYCONFIG_MODE_INFO_TYPE_TARGET,
        target.adapterId, target.id);
    if (!sourceMode || !targetMode) return {SelectionCode::QueryFailed, ERROR_RETRY};
    display.matches = MatchesDisplayMode(width, height, sourceMode->sourceMode, target,
                                         targetMode->targetMode.targetVideoSignalInfo);
    if ((display.matches && !sourceWhenMatching) || !needSource) return {};

    if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return r;
    display.source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(display.source),
        source.adapterId, source.id};
    status = DisplayConfigGetDeviceInfo(&display.source.header);
    if (status != ERROR_SUCCESS || !*display.source.viewGdiDeviceName) {
        display.retryableLookup = true;
        return {SelectionCode::QueryFailed, status ? status : ERROR_RETRY};
    }
    // ChangeDisplaySettingsEx acts on a GDI source, not a target. Do not change
    // a source shared with another display, including cross-adapter clones.
    const auto& position = sourceMode->sourceMode.position;
    for (const auto& path : paths) {
        if (&path == selected) continue;
        if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return r;
        const auto& other = path.sourceInfo;
        const auto* otherMode = ModeInfo(modes, other.modeInfoIdx, DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE,
            other.adapterId, other.id);
        if (!otherMode) return {SelectionCode::QueryFailed, ERROR_RETRY};
        const auto& otherPosition = otherMode->sourceMode.position;
        if ((SameAdapter(source.adapterId, other.adapterId) && source.id == other.id) ||
            (position.x == otherPosition.x && position.y == otherPosition.y))
            return {SelectionCode::ClonedSource, ERROR_NOT_SUPPORTED};
    }
    return {};
} catch (const std::bad_alloc&) {
    return {SelectionCode::QueryFailed, ERROR_NOT_ENOUGH_MEMORY};
}

SelectionResult ApplyDisplayMode(std::wstring_view instanceId, const DISPLAYCONFIG_SOURCE_DEVICE_NAME& source,
                                 UINT width, UINT height, const Budget& budget, SelectionGuard* guard)
{
    for (DWORD index = 0; ; ++index) {
        if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return r;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        // EnumDisplaySettingsEx does not promise an extended error at end of list.
        SetLastError(ERROR_SUCCESS);
        if (!EnumDisplaySettingsExW(source.viewGdiDeviceName, index, &mode, EDS_ROTATEDMODE))
            return {SelectionCode::ModeUnavailable, static_cast<LONG>(GetLastError())};
        if (mode.dmPelsWidth != width || mode.dmPelsHeight != height || mode.dmDisplayFrequency != kRefreshHz ||
            mode.dmDisplayOrientation != DMDO_DEFAULT) continue;
        // Recheck PnP ancestry and source isolation just before writing the GDI name.
        ActiveDisplay current;
        auto query = ReadActiveDisplay(instanceId, width, height, true, current, budget);
        if (query.code != SelectionCode::Ok) {
            query.stage = SelectionStage::PreWriteQuery;
            return query;
        }
        if (!current.found || (!current.matches &&
            (!SameAdapter(source.header.adapterId, current.source.header.adapterId) ||
             source.header.id != current.source.header.id ||
             std::wcscmp(source.viewGdiDeviceName, current.source.viewGdiDeviceName) != 0))) {
            return {SelectionCode::SourceChanged, ERROR_RETRY, SelectionStage::PreWriteQuery};
        }
        if (Clock::now() >= budget.deadline) return {SelectionCode::SelectionTimeout, ERROR_TIMEOUT};
        if (const auto r = Check(budget.stop, guard); r.code != SelectionCode::Ok) return r;
        if (const auto r = budget.Poll(); r.code != SelectionCode::Ok) return r;
        if (current.matches) return {};
        // Change only the mode, not the requested position or saved topology.
        mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | (mode.dmFields & DM_DISPLAYORIENTATION);
        const LONG result = ChangeDisplaySettingsExW(current.source.viewGdiDeviceName, &mode, nullptr, 0, nullptr);
        if (result != DISP_CHANGE_SUCCESSFUL) return {SelectionCode::ApplyFailed, result};
        return {};
    }
}

// A rotation only touches an already selected, stable display. This budget
// bounds the interruptible lookup; the blocking writes are measured separately.
constexpr auto kRotationLookupTimeout = std::chrono::seconds(2);

std::chrono::microseconds Micros(Clock::duration elapsed) noexcept
{
    return std::chrono::duration_cast<std::chrono::microseconds>(elapsed);
}

// Check/Wait report only these three interruptions.
RotationCode Interruption(SelectionCode code) noexcept
{
    switch (code) {
    case SelectionCode::Cancelled: return RotationCode::Cancelled;
    case SelectionCode::LeaseLost: return RotationCode::LeaseLost;
    default: return RotationCode::WaitFailed;
    }
}

std::chrono::microseconds WriteRotation(detail::RotationSource& source, UINT width, UINT height,
                                        DisplayRotation rotation, LONG& result) noexcept
{
    const auto mode = detail::BuildRotationMode(width, height, rotation);
    const auto start = Clock::now();
    result = source.Apply(mode);
    return Micros(Clock::now() - start);
}

RotationResult LookupFailure(RotationResult result, SelectionResult lookup) noexcept
{
    result.code = lookup.code == SelectionCode::Cancelled ? RotationCode::Cancelled
        : lookup.code == SelectionCode::WaitFailed ? RotationCode::WaitFailed : RotationCode::LookupFailed;
    result.nativeCode = lookup.nativeCode;
    result.lookup = lookup;
    result.restore = RestoreCode::Kept;
    return result;
}

// Valid only while the ActiveDisplay holding the GDI name is in scope.
class NativeRotationSource final : public detail::RotationSource {
public:
    explicit NativeRotationSource(PCWSTR name) noexcept : m_name(name) {}
    bool ReadCurrent(DisplaySettings& settings, LONG& error) noexcept override
    {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        // As for enumeration, no extended error is promised; 0 then means none was reported.
        SetLastError(ERROR_SUCCESS);
        if (!EnumDisplaySettingsExW(m_name, ENUM_CURRENT_SETTINGS, &mode, 0)) {
            error = static_cast<LONG>(GetLastError());
            return false;
        }
        // Read regardless of dmFields, as the documented orientation sample does.
        settings = {mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency, mode.dmDisplayOrientation};
        return true;
    }
    LONG Apply(const DEVMODEW& mode) noexcept override
    {
        DEVMODEW request = mode; // The API takes a mutable DEVMODE.
        return ChangeDisplaySettingsExW(m_name, &request, nullptr, 0, nullptr);
    }
private:
    PCWSTR m_name;
};
} // namespace

detail::OwnershipProbe detail::CombineOwnership(OwnershipProbe left, OwnershipProbe right) noexcept
{
    if (Interrupted(left)) return left;
    if (Interrupted(right)) return right;
    if (left.matched || right.matched) return {{}, true};
    if (left.result.code == SelectionCode::Ok) return right;
    if (right.result.code == SelectionCode::Ok) return left;
    // Two failed lookups and only one diagnostic slot. Keep an actual code,
    // with a stable tie-break independent of the order returned by CCD.
    return left.result.nativeCode <= right.result.nativeCode ? left : right;
}

SelectionResult detail::FinishConfirmation(HANDLE stop, SelectionGuard* guard, Clock::time_point deadline,
                                           Clock::time_point (*now)() noexcept) noexcept
{
    const SelectionResult timeout{SelectionCode::ConfirmationTimeout, ERROR_TIMEOUT};
    if (now() >= deadline) return timeout;
    auto r = Check(stop, guard);
    if (r.code == SelectionCode::Ok && guard) r = Wait(stop, 0); // stop during a successful probe
    if (r.code != SelectionCode::Ok && r.code != SelectionCode::Cancelled) return r;
    if (now() >= deadline) return timeout;
    // A timely CCD readback already confirmed the mode. The caller still sees
    // cancellation, marked with the ConfirmedReadback stage.
    if (r.code == SelectionCode::Cancelled) r.stage = SelectionStage::ConfirmedReadback;
    return r;
}

SelectionResult SelectDisplayMode(std::wstring_view instanceId, UINT width, UINT height,
                                  HANDLE stopEvent, SelectionGuard* guard) noexcept
{
    if (instanceId.empty() || instanceId.size() > MAX_DEVICE_ID_LEN || instanceId.find(L'\0') != instanceId.npos)
        return {SelectionCode::QueryFailed, ERROR_INVALID_DATA, SelectionStage::ActiveQuery};
    const Budget budget{stopEvent, Clock::now() + kModeTimeout};
    bool found = false;
    bool applied = false;
    LONG lastError = ERROR_SUCCESS;
    while (Clock::now() < budget.deadline) {
        if (const auto r = Check(stopEvent, guard); r.code != SelectionCode::Ok) return r;
        ActiveDisplay display;
        auto query = ReadActiveDisplay(instanceId, width, height, !applied, display, budget);
        found = found || display.found;
        if (query.code == SelectionCode::SelectionTimeout) break;
        if (query.code != SelectionCode::Ok) {
            query.stage = SelectionStage::ActiveQuery;
            if (query.code != SelectionCode::QueryFailed || (!display.retryableLookup &&
                query.nativeCode != ERROR_RETRY && query.nativeCode != ERROR_INSUFFICIENT_BUFFER)) return query;
            lastError = query.nativeCode;
        } else if (display.found) {
            lastError = ERROR_SUCCESS;
        } // An empty topology contributes no diagnosis; don't erase an actual error.
        if (Clock::now() >= budget.deadline) break;
        if (query.code == SelectionCode::Ok && display.found) {
            if (display.matches) {
                return detail::FinishConfirmation(stopEvent, guard, budget.deadline, []() noexcept { return Clock::now(); });
            }
            if (!applied) {
                const auto r = ApplyDisplayMode(instanceId, display.source, width, height, budget, guard);
                if (r.code != SelectionCode::Ok) return r;
                applied = true;
            }
        }
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(budget.deadline - Clock::now());
        if (left.count() <= 0) break;
        const auto ms = static_cast<DWORD>((std::min)(left, kModePoll).count());
        if (const auto r = Wait(stopEvent, ms); r.code != SelectionCode::Ok) return r;
    }
    return {found ? SelectionCode::ConfirmationTimeout : SelectionCode::InactiveTimeout,
            lastError ? lastError : ERROR_TIMEOUT};
}

SelectionResult SelectDisplayMode(std::wstring_view instanceId, UINT width, UINT height,
                                  std::stop_token stop, SelectionGuard* guard) noexcept
{
    struct StopEvent {
        HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~StopEvent() { if (handle) CloseHandle(handle); }
    } event;
    if (!event.handle) return {SelectionCode::WaitFailed, static_cast<LONG>(GetLastError())};
    const std::stop_callback wake(stop, [h = event.handle]() noexcept { SetEvent(h); });
    return SelectDisplayMode(instanceId, width, height, event.handle, guard);
}

SelectionResult FindDisplay(std::wstring_view instanceId, std::wstring& gdiDeviceName, HANDLE stopEvent) noexcept
{
    gdiDeviceName.clear();
    if (instanceId.empty() || instanceId.size() > MAX_DEVICE_ID_LEN || instanceId.find(L'\0') != instanceId.npos)
        return {SelectionCode::QueryFailed, ERROR_INVALID_DATA, SelectionStage::ActiveQuery};
    const Budget budget{stopEvent, Clock::now() + kRotationLookupTimeout};
    for (;;) {
        ActiveDisplay display;
        // Any size: only the source name is needed, so request it even on a match.
        auto query = ReadActiveDisplay(instanceId, 1, 1, true, display, budget, true);
        if (query.code == SelectionCode::Ok) {
            if (!display.found) return {SelectionCode::InactiveTimeout, ERROR_NOT_FOUND, SelectionStage::ActiveQuery};
            try {
                gdiDeviceName = display.source.viewGdiDeviceName;
            } catch (...) {
                return {SelectionCode::QueryFailed, ERROR_OUTOFMEMORY, SelectionStage::ActiveQuery};
            }
            return {};
        }
        query.stage = SelectionStage::ActiveQuery;
        const bool retry = query.code == SelectionCode::QueryFailed && (display.retryableLookup ||
            query.nativeCode == ERROR_RETRY || query.nativeCode == ERROR_INSUFFICIENT_BUFFER);
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(budget.deadline - Clock::now());
        if (!retry || left.count() <= 0) return query;
        if (const auto waited = Wait(stopEvent, static_cast<DWORD>((std::min)(left, kModePoll).count()));
            waited.code != SelectionCode::Ok) return waited;
    }
}

SelectionResult FindDisplay(std::wstring_view instanceId, std::wstring& gdiDeviceName, std::stop_token stop) noexcept
{
    struct StopEvent {
        HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~StopEvent() { if (handle) CloseHandle(handle); }
    } event;
    if (!event.handle) return {SelectionCode::WaitFailed, static_cast<LONG>(GetLastError())};
    const std::stop_callback wake(stop, [h = event.handle]() noexcept { SetEvent(h); });
    return FindDisplay(instanceId, gdiDeviceName, event.handle);
}

std::optional<DisplayRotation> RotationFromDegrees(std::uint32_t degrees) noexcept
{
    switch (degrees) {
    case 0: return DisplayRotation::Identity;
    case 90: return DisplayRotation::Rotate90;
    case 180: return DisplayRotation::Rotate180;
    case 270: return DisplayRotation::Rotate270;
    default: return std::nullopt;
    }
}

std::uint16_t RotationDegrees(DisplayRotation rotation) noexcept
{
    switch (rotation) {
    case DisplayRotation::Identity: return 0;
    case DisplayRotation::Rotate90: return 90;
    case DisplayRotation::Rotate180: return 180;
    case DisplayRotation::Rotate270: return 270;
    }
    return UINT16_MAX; // Not a DMDO_* value; never a valid rotation in degrees.
}

std::optional<DisplayRotation> detail::RotationFromDmdo(DWORD orientation) noexcept
{
    switch (orientation) {
    case DMDO_DEFAULT: return DisplayRotation::Identity;
    case DMDO_90: return DisplayRotation::Rotate90;
    case DMDO_180: return DisplayRotation::Rotate180;
    case DMDO_270: return DisplayRotation::Rotate270;
    default: return std::nullopt;
    }
}

detail::DesktopSize detail::RotatedSize(UINT width, UINT height, DisplayRotation rotation) noexcept
{
    const bool swap = rotation == DisplayRotation::Rotate90 || rotation == DisplayRotation::Rotate270;
    return swap ? DesktopSize{height, width} : DesktopSize{width, height};
}

DEVMODEW detail::BuildRotationMode(UINT width, UINT height, DisplayRotation rotation) noexcept
{
    // As in the documented orientation sample, the requested size is the
    // turned desktop's: swapped together with an odd quarter turn.
    const auto desktop = RotatedSize(width, height, rotation);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    mode.dmFields = kRotationFields;
    mode.dmPelsWidth = desktop.width;
    mode.dmPelsHeight = desktop.height;
    mode.dmDisplayFrequency = kRefreshHz;
    mode.dmDisplayOrientation = static_cast<DWORD>(rotation);
    return mode;
}

std::optional<DisplayRotation> detail::SessionRotation(const DisplaySettings& settings, UINT width, UINT height) noexcept
{
    const auto rotation = RotationFromDmdo(settings.orientation);
    if (!rotation || settings.frequency != kRefreshHz) return std::nullopt;
    const auto desktop = RotatedSize(width, height, *rotation);
    if (settings.width != desktop.width || settings.height != desktop.height) return std::nullopt;
    return rotation;
}

RotationResult detail::RotateSource(RotationSource& source, UINT width, UINT height, DisplayRotation rotation,
                                    HANDLE stop, SelectionGuard* guard) noexcept
{
    RotationResult result;
    result.requested = rotation;
    const auto finish = [&result](RotationCode code, LONG nativeCode, RestoreCode restore) noexcept {
        result.code = code;
        result.nativeCode = nativeCode;
        result.restore = restore;
        return result;
    };
    DisplaySettings settings;
    LONG error = ERROR_SUCCESS;
    if (!source.ReadCurrent(settings, error)) return finish(RotationCode::ReadFailed, error, RestoreCode::Kept);
    result.before = settings;
    result.previous = SessionRotation(settings, width, height);
    // A rotation never changes the mode itself; any other mode is not this session's.
    if (!result.previous) return finish(RotationCode::UnexpectedMode, ERROR_INVALID_DATA, RestoreCode::Kept);
    if (*result.previous == rotation) { // Already in effect (e.g. after display selection): no write.
        result.actual = result.previous;
        return result;
    }
    if (const auto r = Check(stop, guard); r.code != SelectionCode::Ok)
        return finish(Interruption(r.code), r.nativeCode, RestoreCode::Kept);

    result.applied = true;
    result.applyDuration = WriteRotation(source, width, height, rotation, result.changeResult);
    // A stopping owner ends the session; the next display selection resets the rotation.
    if (const auto r = Wait(stop, 0); r.code != SelectionCode::Ok)
        return finish(Interruption(r.code), r.nativeCode, RestoreCode::Skipped);
    // Read back even after a failed call: it may have taken partial effect.
    error = ERROR_SUCCESS;
    if (source.ReadCurrent(settings, error)) {
        result.after = settings;
        result.actual = SessionRotation(settings, width, height);
    }
    const bool succeeded = result.changeResult == DISP_CHANGE_SUCCESSFUL;
    if (succeeded && result.actual == rotation) return result;

    const auto code = succeeded ? RotationCode::ReadbackMismatch : RotationCode::ApplyFailed;
    const LONG nativeCode = !succeeded ? result.changeResult : (result.after ? ERROR_INVALID_DATA : error);
    if (result.actual == result.previous) return finish(code, nativeCode, RestoreCode::Kept);
    if (const auto r = Wait(stop, 0); r.code != SelectionCode::Ok) return finish(code, nativeCode, RestoreCode::Skipped);
    // One restore attempt; the caller decides whether the session can continue.
    result.restoreDuration = WriteRotation(source, width, height, *result.previous, result.restoreResult);
    if (source.ReadCurrent(settings, error)) result.restored = SessionRotation(settings, width, height);
    const bool restored = result.restoreResult == DISP_CHANGE_SUCCESSFUL && result.restored == result.previous;
    return finish(code, nativeCode, restored ? RestoreCode::Restored : RestoreCode::Failed);
}

RotationResult SetDisplayRotation(std::wstring_view instanceId, UINT width, UINT height, DisplayRotation rotation,
                                  HANDLE stopEvent, SelectionGuard* guard) noexcept
{
    const auto start = Clock::now();
    RotationResult result;
    result.requested = rotation;
    result.restore = RestoreCode::Kept;
    if (instanceId.empty() || instanceId.size() > MAX_DEVICE_ID_LEN || instanceId.find(L'\0') != instanceId.npos ||
        width == 0 || height == 0 || !detail::RotationFromDmdo(static_cast<DWORD>(rotation))) {
        result.code = RotationCode::InvalidArgument;
        result.nativeCode = ERROR_INVALID_PARAMETER;
        result.totalDuration = Micros(Clock::now() - start);
        return result;
    }
    const Budget budget{stopEvent, start + kRotationLookupTimeout};
    for (;;) {
        ActiveDisplay display;
        auto query = ReadActiveDisplay(instanceId, width, height, true, display, budget, true);
        if (query.code == SelectionCode::Ok) {
            if (display.found) {
                NativeRotationSource source(display.source.viewGdiDeviceName);
                result = detail::RotateSource(source, width, height, rotation, stopEvent, guard);
            } else { // A completed lookup: the display is gone, not settling.
                result.code = RotationCode::NotFound;
                result.nativeCode = ERROR_NOT_FOUND;
            }
            break;
        }
        query.stage = SelectionStage::ActiveQuery;
        // As in SelectDisplayMode, retry only a lookup that raced a topology change.
        const bool retry = query.code == SelectionCode::QueryFailed && (display.retryableLookup ||
            query.nativeCode == ERROR_RETRY || query.nativeCode == ERROR_INSUFFICIENT_BUFFER);
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(budget.deadline - Clock::now());
        if (retry && left.count() > 0) {
            const auto waited = Wait(stopEvent, static_cast<DWORD>((std::min)(left, kModePoll).count()));
            if (waited.code == SelectionCode::Ok) continue;
            query = waited;
        }
        result = LookupFailure(result, query);
        break;
    }
    result.totalDuration = Micros(Clock::now() - start);
    return result;
}

RotationResult SetDisplayRotation(std::wstring_view instanceId, UINT width, UINT height, DisplayRotation rotation,
                                  std::stop_token stop, SelectionGuard* guard) noexcept
{
    struct StopEvent {
        HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~StopEvent() { if (handle) CloseHandle(handle); }
    } event;
    if (!event.handle) {
        RotationResult result;
        result.code = RotationCode::WaitFailed;
        result.nativeCode = static_cast<LONG>(GetLastError());
        result.requested = rotation;
        result.restore = RestoreCode::Kept;
        return result;
    }
    const std::stop_callback wake(stop, [h = event.handle]() noexcept { SetEvent(h); });
    return SetDisplayRotation(instanceId, width, height, rotation, event.handle, guard);
}

} // namespace lumaidd::client

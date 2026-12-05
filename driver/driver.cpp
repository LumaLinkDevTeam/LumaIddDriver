// Copyright (c) Microsoft Corporation
// Adapted from the Indirect Display Driver Sample. SPDX-License-Identifier: MS-PL
#define NOMINMAX
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <initguid.h>
#include <devpkey.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <avrt.h>
#include <d3d11_2.h>
#include <dxgi1_5.h>
#include <wrl.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>

#include "device_contract.h"
#include "monitor_description.h"
#include "shared_texture_slots.h"
#include "frame_pipe.h"
#include "driver_event_log.h"

namespace lumaidd::driver {
namespace {

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::Event;

// Each device exposes exactly one mode: its creation-time size at kRefreshHz.
constexpr UINT kModeCount = 1;
constexpr DWORD kFrameWaitMs = 16;

// Device instance ID text, NUL-terminated (PnP MAX_DEVICE_ID_LEN includes the NUL).
using InstanceText = wchar_t[protocol::ipc::kMaxInstanceBytes + 1];

void LogMode(const wchar_t* message, ModeSize mode)
{
    wchar_t text[160]{};
    if (mode.IsSet()) {
        swprintf_s(text, _countof(text), L"LumaIddDriver: %ls: %ux%u @ %u Hz\n", message,
            mode.width, mode.height, kRefreshHz);
    } else {
        swprintf_s(text, _countof(text), L"LumaIddDriver: %ls: no active mode committed\n", message);
    }
    OutputDebugStringW(text);
}

DISPLAYCONFIG_VIDEO_SIGNAL_INFO MakeSignal(ModeSize mode, bool isMonitorMode)
{
    DISPLAYCONFIG_VIDEO_SIGNAL_INFO signal{};
    signal.totalSize.cx = signal.activeSize.cx = mode.width;
    signal.totalSize.cy = signal.activeSize.cy = mode.height;
    signal.AdditionalSignalInfo.vSyncFreqDivider = isMonitorMode ? 0 : 1;
    signal.AdditionalSignalInfo.videoStandard = 255;
    signal.vSyncFreq = {kRefreshHz, 1};
    signal.hSyncFreq = {kRefreshHz * mode.height, 1};
    signal.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    signal.pixelRate = static_cast<UINT64>(kRefreshHz) * mode.width * mode.height;
    return signal;
}

// Why a SwapChain worker left its loop, recorded only on the exit paths and
// reported (Event Log ID 52 or 55) after the chain is retired.
struct ChainExit {
    events::SwapChainEnd reason = events::SwapChainEnd::StopRequested;
    HRESULT result = S_OK;
    ModeSize surface{}; // The rejected surface size; SurfaceMismatch only.
};

class SwapChainProcessor {
public:
    SwapChainProcessor(const IDARG_IN_SETSWAPCHAIN& args, ModeSize supportedMode, const ModeState& modes) noexcept
        : m_swapChain(args.hSwapChain), m_renderAdapter(args.RenderAdapterLuid),
          m_frameEvent(args.hNextSurfaceAvailable), m_supportedMode(supportedMode), m_modes(modes)
    {
    }

    // On failure failedStep names the step for the Event Log (ID 51).
    bool Start(const protocol::ipc::InstanceId& instance, const wchar_t*& failedStep) noexcept
    {
        m_slots = SharedTextureSlots::Create(m_renderAdapter);
        if (!m_slots) {
            failedStep = L"the shared texture pool creation";
            return false;
        }
        m_stopEvent.Attach(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!m_stopEvent.Get()) {
            failedStep = L"the stop event creation";
            return false;
        }
        if (!m_framePipe.Start(m_slots, m_stopEvent.Get(), instance)) {
            failedStep = L"the Frame Pipe thread start";
            return false;
        }
        try {
            m_thread = std::jthread([this](std::stop_token stop) { Run(stop); });
        } catch (...) {
            failedStep = L"the SwapChain worker thread start";
            return false;
        }
        return true;
    }

    void RequestStop() noexcept
    {
        if (m_slots) {
            m_slots->StopPublishing();
        }
        m_thread.request_stop();
    }

    std::shared_ptr<SharedTextureSlots> SharedTextures() const noexcept { return m_slots; }

    ~SwapChainProcessor()
    {
        if (m_thread.joinable()) {
            RequestStop();
            m_thread.join();
        }
        if (m_slots) {
            m_slots->Invalidate();
        }
    }

private:
    HRESULT SetRenderDevice()
    {
        ComPtr<IDXGIFactory5> factory;
        HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(factory.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapterByLuid(m_renderAdapter, IID_PPV_ARGS(adapter.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            m_device.GetAddressOf(), nullptr, m_deviceContext.GetAddressOf());
        if (FAILED(hr)) {
            return hr;
        }
        ComPtr<IDXGIDevice> dxgiDevice;
        hr = m_device.As(&dxgiDevice);
        if (FAILED(hr)) {
            return hr;
        }
        IDARG_IN_SWAPCHAINSETDEVICE args{};
        args.pDevice = dxgiDevice.Get();
        return IddCxSwapChainSetDevice(m_swapChain, &args);
    }

    void Run(std::stop_token stop)
    {
        // A stop request wakes the event wait as well as ending the acquire loop.
        std::stop_callback wakeOnStop(stop, [this] { SetEvent(m_stopEvent.Get()); });
        DWORD taskIndex = 0;
        const HANDLE task = AvSetMmThreadCharacteristicsW(L"Distribution", &taskIndex);
        bool bindFailed = false;
        bool modeMismatch = false;
        ChainExit chainExit;
        if (!stop.stop_requested()) {
            const HRESULT bound = SetRenderDevice();
            bindFailed = FAILED(bound);
            if (bindFailed) {
                chainExit = {events::SwapChainEnd::BindFailed, bound};
            } else {
                modeMismatch = ConsumeFrames(stop, chainExit) == DXGI_ERROR_UNSUPPORTED;
            }
        }
        if (task) {
            AvRevertMmThreadCharacteristics(task);
        }
        // Stop Frame Pipe handoffs and release this generation before deleting the
        // chain. Repeated cleanup in the processor destructor is harmless.
        SetEvent(m_stopEvent.Get()); // Also cancel Pipe waits on device loss/abandon.
        m_slots->Invalidate();
        // As in IddSample, the worker owns deletion after a successful assign.
        // On a render/processing failure this lets IddCx provide a replacement.
        const HRESULT generationFailure = m_slots->GenerationFailure();
        const HRESULT cacheFailure = m_slots->CachedFrameFailure();
        WdfObjectDelete(m_swapChain);
        if (FAILED(generationFailure)) {
            // After completion/chain retirement, never on the frame-copy path.
            // Include the exact failure, never the random resource names.
            wchar_t text[96]{};
            swprintf_s(text, L"LumaIddDriver: named texture generation failed (HRESULT 0x%08lX).\n",
                static_cast<unsigned long>(generationFailure));
            OutputDebugStringW(text);
        } else if (modeMismatch) {
            OutputDebugStringW(L"LumaIddDriver: unsupported or changed SwapChain surface size.\n");
        } else if (bindFailed) {
            OutputDebugStringW(L"LumaIddDriver: could not bind SwapChain to its render adapter.\n");
        }
        // Event Log: every chain's exit reason, also a requested stop.
        events::ReportSwapChainEnded(chainExit.reason, chainExit.result, generationFailure, chainExit.surface,
            m_supportedMode, m_modes.Committed());
        if (FAILED(cacheFailure)) {
            // Non-fatal: frames were still published, but generations rebuilt
            // after a disconnect on this chain started without a first frame.
            wchar_t text[96]{};
            swprintf_s(text, L"LumaIddDriver: last-frame cache unavailable (HRESULT 0x%08lX).\n",
                static_cast<unsigned long>(cacheFailure));
            OutputDebugStringW(text);
            events::ReportLastFrameCacheUnavailable(cacheFailure);
        }
    }

    HRESULT ConsumeFrames(std::stop_token stop, ChainExit& chainExit)
    {
        const HANDLE waitHandles[]{m_stopEvent.Get(), m_frameEvent, m_slots->MaintenanceEvent()};
        SwapChainMode chainMode;
        RebuildSnapshot rebuilt;
        while (!stop.stop_requested()) {
            // Disconnect recovery does not depend on IddCx producing another
            // surface. Maintenance rebuilds the resources and, on this same
            // worker/immediate context, republishes the chain's cached last frame.
            const HRESULT maintained = m_slots->Maintain(m_device.Get(), m_deviceContext.Get(), rebuilt);
            if (maintained != S_OK && maintained != S_FALSE) {
                chainExit = {events::SwapChainEnd::MaintainFailed, maintained};
                return maintained;
            }
            if (maintained == S_OK && rebuilt.generation != 0) {
                events::ReportSharedTexturesRebuilt(rebuilt.generation, rebuilt.width, rebuilt.height);
            }
            IDARG_OUT_RELEASEANDACQUIREBUFFER buffer{};
            const HRESULT acquired = IddCxSwapChainReleaseAndAcquireBuffer(m_swapChain, &buffer);
            if (acquired == E_PENDING) {
                const DWORD wait = WaitForMultipleObjects(ARRAYSIZE(waitHandles), waitHandles, FALSE, kFrameWaitMs);
                if (wait == WAIT_OBJECT_0 + 1 || wait == WAIT_OBJECT_0 + 2 ||
                    wait == WAIT_TIMEOUT) {
                    continue;
                }
                if (wait == WAIT_OBJECT_0) {
                    return S_OK; // Stop requested.
                }
                const HRESULT waitFailure = HRESULT_FROM_WIN32(GetLastError());
                chainExit = {events::SwapChainEnd::WaitFailed, waitFailure};
                return waitFailure;
            }
            if (acquired != S_OK) {
                chainExit = {events::SwapChainEnd::AcquireFailed, acquired};
                return acquired;
            }

            HRESULT processed = DXGI_ERROR_UNSUPPORTED;
            // Exit reason if 'processed' fails; set off the success path only.
            events::SwapChainEnd frameFailure = events::SwapChainEnd::CopyFailed;
            ModeSize rejectedSurface{};
            {
                ComPtr<IDXGIResource> surface;
                surface.Attach(buffer.MetaData.pSurface); // Transfer the acquired reference.
                ComPtr<ID3D11Texture2D> texture;
                if (surface && SUCCEEDED(surface.As(&texture))) {
                    D3D11_TEXTURE2D_DESC desc{};
                    texture->GetDesc(&desc);
                    const ModeSize actual = MatchMode(desc.Width, desc.Height, m_supportedMode);
                    if (chainMode.ConfirmSurface(actual, m_modes)) {
                        // Copy to one free shared slot. S_FALSE is deliberate
                        // backpressure, not a SwapChain processing failure.
                        processed = m_slots->CopyFrame(m_device.Get(), m_deviceContext.Get(), texture.Get());
                    } else {
                        frameFailure = events::SwapChainEnd::SurfaceMismatch;
                        rejectedSurface = {desc.Width, desc.Height};
                    }
                } else {
                    frameFailure = events::SwapChainEnd::SurfaceUnavailable;
                }
                // Both COM references are released here, before notifying IddCx.
            }
            const HRESULT finished = IddCxSwapChainFinishedProcessingFrame(m_swapChain);
            if (FAILED(finished)) {
                chainExit = {events::SwapChainEnd::FinishFailed, finished};
                return finished;
            }
            if (processed != S_OK && processed != S_FALSE) {
                chainExit = {frameFailure, processed, rejectedSurface};
                return processed;
            }
        }
        return S_OK;
    }

    const IDDCX_SWAPCHAIN m_swapChain;
    const LUID m_renderAdapter;
    const HANDLE m_frameEvent; // Borrowed from IddCx; never closed by the driver.
    const ModeSize m_supportedMode; // The monitor's only mode.
    const ModeState& m_modes;
    Event m_stopEvent;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_deviceContext;
    std::shared_ptr<SharedTextureSlots> m_slots;
    std::jthread m_thread;
    FramePipe m_framePipe; // Joined before the borrowed stop event is destroyed.
};

class MonitorContext {
public:
    MonitorContext(ModeSize mode, const protocol::ipc::InstanceId& instance) noexcept
        : supportedMode(mode), m_instance(instance) {}

    NTSTATUS Assign(const IDARG_IN_SETSWAPCHAIN& args)
    {
        std::lock_guard lock(m_processorMutex);
        if (!m_accepting) {
            events::ReportSwapChainAssignRefused(STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        // IddCx.h (1.4) says UNASSIGN notifies us when a chain is no longer
        // valid. It doesn't specify its ordering relative to CommitModes.
        // As in IddSample, Assign also retires any leftover processor before
        // starting the replacement (e.g. after the worker abandoned a chain).
        const bool replaced = m_processor != nullptr;
        if (m_processor) {
            StopProcessor();
        }
        auto processor = std::unique_ptr<SwapChainProcessor>(
            new (std::nothrow) SwapChainProcessor(args, supportedMode, modes));
        if (!processor) {
            events::ReportSwapChainAssignFailed(L"the SwapChain processor allocation",
                STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        LogMode(L"SwapChain assigned (current commit)", modes.Committed());
        const wchar_t* failedStep = L"the SwapChain processor start";
        if (!processor->Start(m_instance, failedStep)) {
            events::ReportSwapChainAssignFailed(failedStep, STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        m_sharedTextures = processor->SharedTextures();
        m_processor = std::move(processor);
        events::ReportSwapChainAssigned({m_instance.text.data(), m_instance.size}, supportedMode, modes.Committed(),
            replaced);
        return STATUS_SUCCESS;
    }

    void Unassign()
    {
        std::lock_guard lock(m_processorMutex);
        const bool hadWorker = m_processor != nullptr;
        StopProcessor();
        events::ReportSwapChainUnassigned(hadWorker);
    }

    void Quiesce()
    {
        std::lock_guard lock(m_processorMutex);
        m_accepting = false;
        if (m_processor) {
            m_processor->RequestStop();
        }
        // Departure triggers unassign (or object cleanup), which joins the worker.
    }

    // The Frame Pipe retains this per-chain pool only for the negotiated resource lifetime.
    // The worker invalidates it before destruction, even if an IPC thread retains it.
    std::shared_ptr<SharedTextureSlots> SharedTextures() noexcept
    {
        std::lock_guard lock(m_processorMutex);
        return m_sharedTextures;
    }

    // The creation-time size (validated at D0Entry); the only mode reported.
    const ModeSize supportedMode;
    ModeState modes;

private:
    void StopProcessor()
    {
        // Join the old worker, which owns its chain's mode latch. Stopping or
        // unassigning a chain must not clear the monitor's latest mode commit.
        m_processor.reset();
        m_sharedTextures.reset();
    }

    const protocol::ipc::InstanceId m_instance;
    std::mutex m_processorMutex;
    bool m_accepting = true;
    std::unique_ptr<SwapChainProcessor> m_processor;
    std::shared_ptr<SharedTextureSlots> m_sharedTextures;
};

struct MonitorObjectContext {
    MonitorContext* context;
};
WDF_DECLARE_CONTEXT_TYPE(MonitorObjectContext);

// A monitor handle IddCx/WDF passes in may lack our context: before
// ArriveMonitor stores it or after the monitor's cleanup deleted it. Callers
// never dereference null; they report Event Log ID 42 and fail the call.
MonitorContext* GetMonitorContext(IDDCX_MONITOR monitor) noexcept
{
    auto* wrapper = monitor ? WdfObjectGet_MonitorObjectContext(monitor) : nullptr;
    return wrapper ? wrapper->context : nullptr;
}

const wchar_t* PowerStateName(WDF_POWER_DEVICE_STATE state) noexcept
{
    switch (state) {
    case WdfPowerDeviceD0:
        return L"D0";
    case WdfPowerDeviceD1:
        return L"D1";
    case WdfPowerDeviceD2:
        return L"D2";
    case WdfPowerDeviceD3:
        return L"D3";
    case WdfPowerDeviceD3Final:
        return L"D3Final";
    case WdfPowerDevicePrepareForHibernation:
        return L"PrepareForHibernation";
    default:
        return L"an unknown power state";
    }
}

class DeviceContext {
public:
    explicit DeviceContext(WDFDEVICE device) noexcept : m_device(device) {}

    NTSTATUS D0Entry(WDF_POWER_DEVICE_STATE previousState);
    NTSTATUS D0Exit(WDF_POWER_DEVICE_STATE targetState);
    NTSTATUS AdapterInitFinished(NTSTATUS initStatus);

private:
    NTSTATUS ReadInstanceId();
    NTSTATUS ReadModeSide(const DEVPROPKEY& key, const wchar_t* side, ULONG& value);
    NTSTATUS ReadModeSize();
    NTSTATUS ReadMonitorName();
    NTSTATUS ReadPhysicalSide(const DEVPROPKEY& key, const wchar_t* side, ULONG& value, bool& present);
    NTSTATUS ReadPhysicalSize();
    NTSTATUS ReadCreationProperties();
    NTSTATUS InitAdapter();
    NTSTATUS ArriveMonitor();
    // Reports the arrival outcome (Event Log ID 40) and returns status.
    NTSTATUS ArrivalResult(const wchar_t* step, NTSTATUS status) const noexcept;
    std::wstring_view InstanceView() const noexcept { return {m_instanceText, m_instanceLength}; }

    const WDFDEVICE m_device;
    // Only the three lifecycle callbacks take this lock. Monitor callbacks can
    // be issued by IddCx during arrival/departure and use separate state.
    std::mutex m_lifecycleMutex;
    IDDCX_ADAPTER m_adapter = nullptr; // IddCx/WDF owns it for the device lifetime.
    IDDCX_MONITOR m_monitor = nullptr;
    NTSTATUS m_adapterStatus = STATUS_PENDING;
    // Set only from valid creation properties, before InitAdapter.
    ModeSize m_mode{};
    InstanceText m_instanceText{};
    std::size_t m_instanceLength = 0;
    protocol::ipc::InstanceId m_instance{};
    char m_monitorName[protocol::kMaxMonitorNameChars + 1]{};
    PhysicalSize m_physical{};
    bool m_powered = false;
};

struct DeviceObjectContext {
    DeviceContext* context;
};
WDF_DECLARE_CONTEXT_TYPE(DeviceObjectContext);

void LogModeProperty(const wchar_t* side, const wchar_t* problem, NTSTATUS status)
{
    wchar_t text[192]{};
    swprintf_s(text, L"LumaIddDriver: %ls property %ls (NTSTATUS 0x%08lX); no display mode is exposed.\n",
        side, problem, static_cast<unsigned long>(status));
    OutputDebugStringW(text);
    events::ReportModePropertyError(side, problem, status);
}

NTSTATUS DeviceContext::ReadInstanceId()
{
    // Bind this device's monitor, Frame Pipe and Event Log records to the
    // devnode actually hosting us, never to the model's shared hardware ID.
    WDF_DEVICE_PROPERTY_DATA property;
    WDF_DEVICE_PROPERTY_DATA_INIT(&property, &DEVPKEY_Device_InstanceId);
    InstanceText raw{};
    ULONG bytes = 0;
    DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
    const NTSTATUS queried = WdfDeviceQueryPropertyEx(m_device, &property, sizeof(raw), raw, &bytes, &type);
    if (!NT_SUCCESS(queried)) {
        LogModeProperty(L"instance ID", L"could not be read", queried);
        return queried;
    }
    protocol::ipc::InstanceId instance;
    if (type != DEVPROP_TYPE_STRING || bytes < sizeof(wchar_t) || bytes > sizeof(raw) ||
        bytes % sizeof(wchar_t) != 0 || raw[bytes / sizeof(wchar_t) - 1] != L'\0' ||
        !protocol::ipc::SetInstanceId({raw, bytes / sizeof(wchar_t) - 1}, instance)) {
        LogModeProperty(L"instance ID", L"is not a supported device instance ID", STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    std::copy(std::begin(raw), std::end(raw), std::begin(m_instanceText));
    m_instanceLength = bytes / sizeof(wchar_t) - 1;
    m_instance = instance;
    return STATUS_SUCCESS;
}

NTSTATUS DeviceContext::ReadMonitorName()
{
    // Optional: without the property the default name is used.
    WDF_DEVICE_PROPERTY_DATA property;
    WDF_DEVICE_PROPERTY_DATA_INIT(&property, &kMonitorNameKey);
    wchar_t raw[protocol::kMaxMonitorNameChars + 1]{};
    ULONG bytes = 0;
    DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
    const NTSTATUS status = WdfDeviceQueryPropertyEx(m_device, &property, sizeof(raw), raw, &bytes, &type);
    const char* fallback = protocol::kDefaultMonitorName;
    std::size_t length = 0;
    if (status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_NOT_FOUND) {
        while (fallback[length]) {
            m_monitorName[length] = fallback[length];
            ++length;
        }
        m_monitorName[length] = '\0';
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status) || type != DEVPROP_TYPE_STRING || bytes < sizeof(wchar_t) ||
        bytes % sizeof(wchar_t) != 0 || raw[bytes / sizeof(wchar_t) - 1] != L'\0' ||
        !protocol::IsValidMonitorName(std::wstring_view{raw, bytes / sizeof(wchar_t) - 1})) {
        LogModeProperty(L"monitor name", L"is not 1-13 printable ASCII characters",
            NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status);
        return NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    }
    length = bytes / sizeof(wchar_t) - 1;
    for (std::size_t i = 0; i < length; ++i) m_monitorName[i] = static_cast<char>(raw[i]);
    m_monitorName[length] = '\0';
    return STATUS_SUCCESS;
}

NTSTATUS DeviceContext::ReadPhysicalSide(const DEVPROPKEY& key, const wchar_t* side, ULONG& value, bool& present)
{
    WDF_DEVICE_PROPERTY_DATA property;
    WDF_DEVICE_PROPERTY_DATA_INIT(&property, &key);
    value = 0;
    present = false;
    ULONG size = 0;
    DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
    const NTSTATUS status = WdfDeviceQueryPropertyEx(m_device, &property, sizeof(value), &value, &size, &type);
    // UMDF reports a property that was never set as HRESULT ERROR_FILE_NOT_FOUND.
    if (status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_NOT_FOUND ||
        status == static_cast<NTSTATUS>(HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))) {
        return STATUS_SUCCESS;
    }
    if (status == STATUS_BUFFER_TOO_SMALL ||
        (NT_SUCCESS(status) && (type != DEVPROP_TYPE_UINT32 || size != sizeof(value)))) {
        LogModeProperty(side, L"is not a UINT32", status);
        return STATUS_INVALID_PARAMETER;
    }
    if (!NT_SUCCESS(status)) {
        LogModeProperty(side, L"could not be read", status);
        return status;
    }
    present = true;
    return STATUS_SUCCESS;
}

NTSTATUS DeviceContext::ReadPhysicalSize()
{
    // Optional: without both properties a 96 DPI panel is reported.
    ULONG width = 0;
    ULONG height = 0;
    bool hasWidth = false;
    bool hasHeight = false;
    NTSTATUS status = ReadPhysicalSide(kPhysicalWidthKey, L"physical width", width, hasWidth);
    if (NT_SUCCESS(status)) status = ReadPhysicalSide(kPhysicalHeightKey, L"physical height", height, hasHeight);
    if (!NT_SUCCESS(status)) return status;
    if (!hasWidth && !hasHeight) {
        m_physical = DefaultPhysicalSize(m_mode);
        return STATUS_SUCCESS;
    }
    if (hasWidth != hasHeight || !protocol::IsValidPhysicalSize(width, height)) {
        LogModeProperty(L"physical size", L"is not a pair of 1-4095 mm values", STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    m_physical = {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)};
    return STATUS_SUCCESS;
}

NTSTATUS DeviceContext::ReadCreationProperties()
{
    NTSTATUS status = ReadInstanceId();
    if (NT_SUCCESS(status)) status = ReadModeSize();
    if (NT_SUCCESS(status)) status = ReadMonitorName();
    if (NT_SUCCESS(status)) status = ReadPhysicalSize();
    if (!NT_SUCCESS(status)) m_mode = {};
    return status;
}

NTSTATUS DeviceContext::ReadModeSide(const DEVPROPKEY& key, const wchar_t* side, ULONG& value)
{
    WDF_DEVICE_PROPERTY_DATA property;
    WDF_DEVICE_PROPERTY_DATA_INIT(&property, &key);
    value = 0;
    ULONG size = 0;
    DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
    const NTSTATUS status = WdfDeviceQueryPropertyEx(m_device, &property,
        sizeof(value), &value, &size, &type);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_NOT_FOUND) {
        // No built-in fallback size: the creator must declare both sides.
        LogModeProperty(side, L"is missing", status);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (status == STATUS_BUFFER_TOO_SMALL ||
        (NT_SUCCESS(status) && (type != DEVPROP_TYPE_UINT32 || size != sizeof(value)))) {
        LogModeProperty(side, L"is not a UINT32", status);
        return STATUS_INVALID_PARAMETER;
    }
    if (!NT_SUCCESS(status)) {
        LogModeProperty(side, L"could not be read", status);
    }
    return status;
}

NTSTATUS DeviceContext::ReadModeSize()
{
    ULONG width = 0;
    ULONG height = 0;
    NTSTATUS status = ReadModeSide(kModeWidthKey, L"width", width);
    if (NT_SUCCESS(status)) {
        status = ReadModeSide(kModeHeightKey, L"height", height);
    }
    if (NT_SUCCESS(status) && !IsSupportedModeSize(width, height)) {
        // Explicit failure, never a smaller or nearby mode.
        wchar_t text[320]{};
        swprintf_s(text, L"LumaIddDriver: mode %lux%lu is unsupported (each side 1..%u); "
            L"no display mode is exposed.\n", width, height, kMaxModeSide);
        OutputDebugStringW(text);
        status = STATUS_NOT_SUPPORTED;
        events::ReportModeUnsupported(width, height, status);
    }
    m_mode = NT_SUCCESS(status) ? ModeSize{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)}
                                : ModeSize{};
    if (NT_SUCCESS(status)) {
        LogMode(L"device mode from creation properties", m_mode);
    }
    return status;
}

NTSTATUS DeviceContext::InitAdapter()
{
    IDDCX_ENDPOINT_VERSION version{};
    version.Size = sizeof(version);
    version.MajorVer = 1;

    IDDCX_ADAPTER_CAPS caps{};
    caps.Size = sizeof(caps);
    caps.MaxMonitorsSupported = 1;
    caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    caps.EndPointDiagnostics.pEndPointFriendlyName = kDeviceDescription;
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"LumaLinkDevTeam";
    caps.EndPointDiagnostics.pEndPointModelName = L"LumaIddDriver";
    caps.EndPointDiagnostics.pFirmwareVersion = &version;
    caps.EndPointDiagnostics.pHardwareVersion = &version;

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DeviceObjectContext);
    IDARG_IN_ADAPTER_INIT args{};
    args.WdfDevice = m_device;
    args.pCaps = &caps;
    args.ObjectAttributes = &attributes;
    IDARG_OUT_ADAPTER_INIT output{};
    const NTSTATUS status = IddCxAdapterInitAsync(&args, &output);
    events::ReportAdapterInit(status);
    if (NT_SUCCESS(status)) {
        m_adapter = output.AdapterObject;
        // IddCx calls InitFinished after D0Entry returns (as in IddSample).
        WdfObjectGet_DeviceObjectContext(m_adapter)->context = this;
    }
    return status;
}

NTSTATUS DeviceContext::ArrivalResult(const wchar_t* step, NTSTATUS status) const noexcept
{
    events::ReportMonitorArrival(step, m_mode, InstanceView(), status);
    return status;
}

NTSTATUS DeviceContext::ArriveMonitor()
{
    if (m_monitor) {
        // A failed departure must not lead to two active monitor objects.
        return ArrivalResult(L"the check for a monitor that has not departed", STATUS_DEVICE_NOT_READY);
    }
    if (!IsSupportedModeSize(m_mode) || m_instanceLength == 0) {
        // Never a monitor without its one mode or its identity.
        return ArrivalResult(L"the mode check", STATUS_INVALID_DEVICE_STATE);
    }
    // The description carries the mode, so EvtIddCxParseMonitorDescription
    // needs no per-device state, and the identity (name, serial) Windows uses
    // to remember this monitor's settings.
    MonitorDescription description;
    if (!BuildMonitorDescription(m_mode, m_physical, m_monitorName, MonitorSerialNumber(InstanceView()),
                                 description)) {
        return ArrivalResult(L"the monitor description build", STATUS_INVALID_PARAMETER);
    }
    auto context = std::unique_ptr<MonitorContext>(new (std::nothrow) MonitorContext(m_mode, m_instance));
    if (!context) {
        return ArrivalResult(L"the monitor context allocation", STATUS_INSUFFICIENT_RESOURCES);
    }
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, MonitorObjectContext);
    attributes.EvtCleanupCallback = [](WDFOBJECT object) {
        auto* wrapper = WdfObjectGet_MonitorObjectContext(object);
        if (!wrapper) {
            return; // No context on this object: nothing was stored, nothing to delete.
        }
        delete wrapper->context;
        wrapper->context = nullptr;
    };

    IDDCX_MONITOR_INFO info{};
    info.Size = sizeof(info);
    // Report HDMI as in IddSample; Windows decides the INDIRECT_* classification.
    info.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
    info.ConnectorIndex = 0;
    // One container per device instance, so Windows groups each virtual
    // monitor separately.
    const auto container = MonitorContainerBytes(InstanceView());
    static_assert(sizeof(GUID) == std::tuple_size_v<decltype(container)>);
    std::memcpy(&info.MonitorContainerId, container.data(), container.size());
    info.MonitorDescription.Size = sizeof(info.MonitorDescription);
    info.MonitorDescription.Type = description.kind == DescriptionKind::Edid
        ? IDDCX_MONITOR_DESCRIPTION_TYPE_EDID : IDDCX_MONITOR_DESCRIPTION_TYPE_DISPLAYID_AND_EDID;
    info.MonitorDescription.DataSize = static_cast<UINT>(description.size);
    info.MonitorDescription.pData = description.bytes.data();

    IDARG_IN_MONITORCREATE args{};
    args.ObjectAttributes = &attributes;
    args.pMonitorInfo = &info;
    IDARG_OUT_MONITORCREATE output{};
    NTSTATUS status = IddCxMonitorCreate(m_adapter, &args, &output);
    if (!NT_SUCCESS(status)) {
        return ArrivalResult(L"IddCxMonitorCreate", status);
    }

    const IDDCX_MONITOR monitor = output.MonitorObject;
    auto* wrapper = WdfObjectGet_MonitorObjectContext(monitor);
    if (!wrapper) {
        // Never write through a missing wrapper; the unique_ptr frees our context.
        WdfObjectDelete(monitor);
        return ArrivalResult(L"the monitor context lookup", STATUS_INVALID_DEVICE_STATE);
    }
    wrapper->context = context.release();
    IDARG_OUT_MONITORARRIVAL arrival{};
    status = IddCxMonitorArrival(monitor, &arrival);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(monitor);
        return ArrivalResult(L"IddCxMonitorArrival", status);
    }
    m_monitor = monitor;
    return ArrivalResult(L"IddCxMonitorArrival", STATUS_SUCCESS);
}

NTSTATUS DeviceContext::D0Entry(WDF_POWER_DEVICE_STATE previousState)
{
    std::lock_guard lock(m_lifecycleMutex);
    m_powered = true;
    NTSTATUS status = m_adapterStatus;
    const wchar_t* step = nullptr;
    if (!m_adapter) {
        step = L"read the creation properties and start adapter initialization";
        status = ReadCreationProperties();
        if (NT_SUCCESS(status)) {
            status = InitAdapter();
        }
    } else if (status == STATUS_PENDING) {
        step = L"adapter initialization still pending";
        status = STATUS_SUCCESS; // The completion callback will report arrival.
    } else if (NT_SUCCESS(status)) {
        step = L"monitor arrival";
        status = ArriveMonitor();
    } else {
        step = L"adapter initialization had failed";
    }
    if (!NT_SUCCESS(status)) {
        m_powered = false;
    }
    events::ReportD0Entry(PowerStateName(previousState), step, m_mode, InstanceView(), status);
    return status;
}

NTSTATUS DeviceContext::D0Exit(WDF_POWER_DEVICE_STATE targetState)
{
    std::lock_guard lock(m_lifecycleMutex);
    m_powered = false;
    if (!m_monitor) {
        events::ReportD0Exit(PowerStateName(targetState), InstanceView(), L"no monitor", STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }

    MonitorContext* const context = GetMonitorContext(m_monitor);
    if (!context) {
        // Never dereference a missing context. Without it the worker cannot be
        // quiesced, so the monitor is neither departed nor forgotten: as after
        // a failed departure, the next D0Entry's arrival fails explicitly.
        events::ReportMissingMonitorContext(events::MonitorCallback::D0Exit, STATUS_INVALID_DEVICE_STATE);
        events::ReportD0Exit(PowerStateName(targetState), InstanceView(), L"monitor context missing",
            STATUS_INVALID_DEVICE_STATE);
        return STATUS_INVALID_DEVICE_STATE;
    }
    context->Quiesce();
    const NTSTATUS status = IddCxMonitorDeparture(m_monitor);
    events::ReportMonitorDeparture(status);
    if (NT_SUCCESS(status)) {
        // Departure relinquishes the monitor to IddCx; no further use/delete.
        m_monitor = nullptr;
    }
    events::ReportD0Exit(PowerStateName(targetState), InstanceView(),
        NT_SUCCESS(status) ? L"monitor departed" : L"monitor departure failed", status);
    return status;
}

NTSTATUS DeviceContext::AdapterInitFinished(NTSTATUS initStatus)
{
    std::lock_guard lock(m_lifecycleMutex);
    m_adapterStatus = initStatus;
    events::ReportAdapterInitFinished(initStatus, m_powered);
    if (!NT_SUCCESS(initStatus) || !m_powered) {
        return initStatus;
    }
    return ArriveMonitor();
}

EVT_WDF_DRIVER_DEVICE_ADD OnDeviceAdd;
EVT_WDF_DEVICE_D0_ENTRY OnD0Entry;
EVT_WDF_DEVICE_D0_EXIT OnD0Exit;
EVT_IDD_CX_ADAPTER_INIT_FINISHED OnAdapterInitFinished;
EVT_IDD_CX_ADAPTER_COMMIT_MODES OnCommitModes;
EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION OnParseMonitorDescription;
EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES OnGetDefaultModes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES OnQueryTargetModes;
EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN OnAssignSwapChain;
EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN OnUnassignSwapChain;
EVT_WDF_OBJECT_CONTEXT_CLEANUP OnDriverCleanup;

_Use_decl_annotations_
NTSTATUS OnDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDeviceD0Entry = OnD0Entry;
    power.EvtDeviceD0Exit = OnD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &power);

    IDD_CX_CLIENT_CONFIG config;
    IDD_CX_CLIENT_CONFIG_INIT(&config);
    config.EvtIddCxAdapterInitFinished = OnAdapterInitFinished;
    config.EvtIddCxAdapterCommitModes = OnCommitModes;
    config.EvtIddCxParseMonitorDescription = OnParseMonitorDescription;
    config.EvtIddCxMonitorGetDefaultDescriptionModes = OnGetDefaultModes;
    config.EvtIddCxMonitorQueryTargetModes = OnQueryTargetModes;
    config.EvtIddCxMonitorAssignSwapChain = OnAssignSwapChain;
    config.EvtIddCxMonitorUnassignSwapChain = OnUnassignSwapChain;
    NTSTATUS status = IddCxDeviceInitConfig(init, &config);
    if (!NT_SUCCESS(status)) {
        events::ReportDeviceAddFailed(L"IddCxDeviceInitConfig", status);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DeviceObjectContext);
    // Keep the device context alive through cleanup of the IddCx child objects.
    attributes.EvtDestroyCallback = [](WDFOBJECT object) {
        delete WdfObjectGet_DeviceObjectContext(object)->context;
    };
    WDFDEVICE device = nullptr;
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        events::ReportDeviceAddFailed(L"WdfDeviceCreate", status);
        return status;
    }
    auto* wrapper = WdfObjectGet_DeviceObjectContext(device);
    wrapper->context = new (std::nothrow) DeviceContext(device);
    if (!wrapper->context) {
        events::ReportDeviceAddFailed(L"the device context allocation", STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = IddCxDeviceInitialize(device);
    if (!NT_SUCCESS(status)) {
        events::ReportDeviceAddFailed(L"IddCxDeviceInitialize", status);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS OnD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previousState)
{
    return WdfObjectGet_DeviceObjectContext(device)->context->D0Entry(previousState);
}

_Use_decl_annotations_
NTSTATUS OnD0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE targetState)
{
    return WdfObjectGet_DeviceObjectContext(device)->context->D0Exit(targetState);
}

_Use_decl_annotations_
NTSTATUS OnAdapterInitFinished(IDDCX_ADAPTER adapter, const IDARG_IN_ADAPTER_INIT_FINISHED* args)
{
    return WdfObjectGet_DeviceObjectContext(adapter)->context->AdapterInitFinished(args->AdapterInitStatus);
}

// Event Log ID 72 for a vetoed path, with the proposed signal.
void ReportRejectedCommit(const wchar_t* reason, UINT path, const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& signal,
                          ModeSize supported, NTSTATUS status) noexcept
{
    events::ReportCommitRejected(reason, path, signal.activeSize.cx, signal.activeSize.cy, supported,
        signal.vSyncFreq.Numerator, signal.vSyncFreq.Denominator, signal.AdditionalSignalInfo.vSyncFreqDivider,
        static_cast<std::uint32_t>(signal.scanLineOrdering), status);
}

_Use_decl_annotations_
NTSTATUS OnCommitModes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES* args)
{
    for (UINT i = 0; i < args->PathCount; ++i) {
        const auto& path = args->pPaths[i];
        const bool active = (path.Flags & IDDCX_PATH_FLAGS_ACTIVE) != 0;
        const auto& signal = path.TargetVideoSignalInfo;
        if (!path.MonitorObject) {
            if (active) {
                ReportRejectedCommit(L"the active path has no monitor", i, signal, ModeSize{},
                    STATUS_INVALID_PARAMETER);
                return STATUS_INVALID_PARAMETER;
            }
            continue;
        }
        // CommitModes provides the monitor's target mode; IddCx owns chain
        // replacement. A chain's worker cannot veto this commit.
        auto* context = GetMonitorContext(path.MonitorObject);
        if (!context) {
            events::ReportMissingMonitorContext(events::MonitorCallback::CommitModes, STATUS_INVALID_DEVICE_STATE);
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (active) {
            // Only the monitor's creation-time size; a swapped or other size is not offered.
            const ModeSize proposed = MatchMode(signal.activeSize.cx, signal.activeSize.cy, context->supportedMode);
            const auto& rate = signal.vSyncFreq;
            // IddCx.h 1.4 (IDDCX_PATH::TargetVideoSignalInfo) defines desktop Hz as
            // vSyncFreq / divider and says the divisor cannot be zero, despite
            // the contradictory opening sentence. Zero is used for monitor
            // modes, not treated as 1 on an active target; require divider 1.
            if (!context->modes.TryCommitActive(proposed,
                    signal.scanLineOrdering == DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE,
                    rate.Numerator, rate.Denominator, signal.AdditionalSignalInfo.vSyncFreqDivider, kRefreshHz)) {
                ReportRejectedCommit(L"only the monitor's own size at 60 Hz progressive with divider 1 is accepted", i,
                    signal, context->supportedMode, STATUS_NOT_SUPPORTED);
                return STATUS_NOT_SUPPORTED;
            }
            events::ReportCommitAccepted(i, proposed);
        } else {
            context->modes.Commit(ModeSize{});
            events::ReportCommitInactive(i);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS FillMonitorModes(UINT capacity, IDDCX_MONITOR_MODE* buffer, ModeSize mode,
                          UINT& count, UINT& preferredIndex)
{
    if (!IsSupportedModeSize(mode)) {
        count = 0; // No device size known: report no mode rather than a guess.
        return STATUS_INVALID_DEVICE_STATE;
    }
    count = kModeCount;
    if (capacity == 0) {
        return STATUS_SUCCESS; // Count-only query, as in IddSample.
    }
    if (capacity < kModeCount) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    auto& entry = buffer[0];
    entry = {};
    entry.Size = sizeof(entry);
    entry.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    entry.MonitorVideoSignalInfo = MakeSignal(mode, true);
    preferredIndex = 0;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS OnParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* args,
                                   IDARG_OUT_PARSEMONITORDESCRIPTION* output)
{
    // IddCx passes no monitor or adapter here, so the mode is read from the
    // description this driver generated in ArriveMonitor (see
    // monitor_description.h). Anything else is rejected without a mode.
    const auto& description = args->MonitorDescription;
    ModeSize mode{};
    if (description.pData && description.DataSize != 0 &&
        (description.Type == IDDCX_MONITOR_DESCRIPTION_TYPE_EDID ||
         description.Type == IDDCX_MONITOR_DESCRIPTION_TYPE_DISPLAYID_AND_EDID)) {
        mode = ParseMonitorDescription(static_cast<DescriptionKind>(description.Type),
            {static_cast<const std::uint8_t*>(description.pData), description.DataSize});
    }
    if (!mode.IsSet()) {
        output->MonitorModeBufferOutputCount = 0;
        return STATUS_INVALID_PARAMETER;
    }
    return FillMonitorModes(args->MonitorModeBufferInputCount, args->pMonitorModes,
        mode, output->MonitorModeBufferOutputCount, output->PreferredMonitorModeIdx);
}

_Use_decl_annotations_
NTSTATUS OnGetDefaultModes(IDDCX_MONITOR monitor, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* args,
                           IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* output)
{
    const MonitorContext* const context = GetMonitorContext(monitor);
    if (!context) {
        output->DefaultMonitorModeBufferOutputCount = 0; // No mode rather than a guess.
        events::ReportMissingMonitorContext(events::MonitorCallback::GetDefaultModes, STATUS_INVALID_DEVICE_STATE);
        return STATUS_INVALID_DEVICE_STATE;
    }
    const ModeSize mode = context->supportedMode;
    return FillMonitorModes(args->DefaultMonitorModeBufferInputCount, args->pDefaultMonitorModes,
        mode, output->DefaultMonitorModeBufferOutputCount, output->PreferredMonitorModeIdx);
}

_Use_decl_annotations_
NTSTATUS OnQueryTargetModes(IDDCX_MONITOR monitor, const IDARG_IN_QUERYTARGETMODES* args,
                            IDARG_OUT_QUERYTARGETMODES* output)
{
    const MonitorContext* const context = GetMonitorContext(monitor);
    if (!context) {
        output->TargetModeBufferOutputCount = 0;
        events::ReportMissingMonitorContext(events::MonitorCallback::QueryTargetModes, STATUS_INVALID_DEVICE_STATE);
        return STATUS_INVALID_DEVICE_STATE;
    }
    const ModeSize mode = context->supportedMode;
    if (!IsSupportedModeSize(mode)) {
        output->TargetModeBufferOutputCount = 0;
        return STATUS_INVALID_DEVICE_STATE;
    }
    output->TargetModeBufferOutputCount = kModeCount;
    if (args->TargetModeBufferInputCount == 0) {
        return STATUS_SUCCESS;
    }
    if (args->TargetModeBufferInputCount < kModeCount) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    auto& entry = args->pTargetModes[0];
    entry = {};
    entry.Size = sizeof(entry);
    entry.TargetVideoSignalInfo.targetVideoSignalInfo = MakeSignal(mode, false);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS OnAssignSwapChain(IDDCX_MONITOR monitor, const IDARG_IN_SETSWAPCHAIN* args)
{
    MonitorContext* const context = GetMonitorContext(monitor);
    if (!context) {
        // The same failure as a chain that cannot be started.
        events::ReportMissingMonitorContext(events::MonitorCallback::AssignSwapChain,
            STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN);
        return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
    }
    return context->Assign(*args);
}

_Use_decl_annotations_
NTSTATUS OnUnassignSwapChain(IDDCX_MONITOR monitor)
{
    MonitorContext* const context = GetMonitorContext(monitor);
    if (!context) {
        // No context, no processor: its deletion already joined the worker.
        events::ReportMissingMonitorContext(events::MonitorCallback::UnassignSwapChain, STATUS_INVALID_DEVICE_STATE);
        return STATUS_INVALID_DEVICE_STATE;
    }
    context->Unassign();
    return STATUS_SUCCESS;
}

// WDFDRIVER cleanup at driver unload (never DllMain): stop the Event Log
// writer, bounded; every device and its threads are already gone.
_Use_decl_annotations_
void OnDriverCleanup(WDFOBJECT)
{
    events::StopWriter();
}

} // namespace
} // namespace lumaidd::driver

extern "C" DRIVER_INITIALIZE DriverEntry;

extern "C" BOOL WINAPI DllMain(HINSTANCE, UINT, LPVOID)
{
    return TRUE;
}

_Use_decl_annotations_
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, lumaidd::driver::OnDeviceAdd);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.EvtCleanupCallback = lumaidd::driver::OnDriverCleanup;
    const NTSTATUS status = WdfDriverCreate(driver, registryPath, &attributes, &config, WDF_NO_HANDLE);
    if (NT_SUCCESS(status)) {
        // A writer that cannot start leaves OutputDebugStringW only; loading
        // never depends on it.
        lumaidd::driver::events::StartWriter();
        lumaidd::driver::events::ReportDriverLoaded();
    }
    return status;
}

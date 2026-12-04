// SPDX-License-Identifier: MS-PL
#pragma once

#include "driver_event_queue.h"
#include "mode_state.h"

#include <cstdint>
#include <string_view>

// Application Event Log of source "LumaIddDriver".
//
// Each Report* function formats into fixed buffers on the caller's stack and
// enqueues the event (a missing AssignSwapChain context has both IDs 51 and 42).
// None of them calls ReportEventW, allocates, takes a
// lock or waits, so IddCx/WDF callbacks (also inside m_lifecycleMutex or a
// monitor's processor mutex), SwapChain workers and Frame Pipe threads may
// call them. They are not for the per-frame path. A dedicated writer thread
// formats nothing but the queue-drop note and calls ReportEventW. Insertion
// strings: 1 = one complete English sentence, 2 = "key=value" fields,
// 3 = "queue_dropped=<n>". No text contains a shared texture's random name.
//
// NTSTATUS and HRESULT values are passed as long (their underlying LONG), so
// this header needs neither the WDK nor <windows.h>.
namespace lumaidd::driver::events {

// Event IDs (all within 1..1000, the range of the INF message file). Success is Information and
// failure Error unless noted.
enum class Id : std::uint16_t {
    DriverLoaded = 1,              // DriverEntry succeeded (host process ID)
    DriverUnloading = 2,           // WDFDRIVER cleanup: the writer's last record
    DeviceAddFailed = 10,          // OnDeviceAdd step that failed
    AdapterInit = 20,              // IddCxAdapterInitAsync result
    AdapterInitFinished = 21,      // EvtIddCxAdapterInitFinished status
    D0Entry = 30,                  // previous power state, step, mode, status
    D0Exit = 31,                   // target power state, monitor outcome, status
    MonitorArrival = 40,           // IddCxMonitorArrival or the step before it that failed
    MonitorDeparture = 41,         // IddCxMonitorDeparture status
    MissingMonitorContext = 42,    // a callback got a monitor without context (throttled)
    SwapChainAssigned = 50,        // monitor and committed mode
    SwapChainAssignFailed = 51,    // Error for each rejection path; step distinguishes the failures
    SwapChainFailed = 52,          // worker ended abnormally: reason, HRESULT, sizes
    LastFrameCacheUnavailable = 53, // Warning
    SwapChainUnassigned = 54,
    SwapChainStopped = 55,         // worker ended on a stop request
    SharedTexturesRebuilt = 56,    // generation rebuilt after a Frame Pipe disconnect
    FramePipeError = 60,           // operation and Win32 error
    FramePipeClientAttached = 61,  // generation offered and confirmed Ready
    FramePipeSessionEnded = 62,    // session end invalidated its generation
    ModeProperty = 70,             // creation-time mode property missing/malformed/unsupported
    CommitModesAccepted = 71,      // active path committed, or inactive path cleared
    CommitModesRejected = 72,      // vetoed path and its signal (throttled)
};

// Why a SwapChain worker left its loop (IDs 52 and 55).
enum class SwapChainEnd : std::uint8_t {
    StopRequested,
    BindFailed,         // SetRenderDevice (render adapter, D3D11 device, SetDevice)
    MaintainFailed,     // rebuilding a generation after a disconnect
    WaitFailed,         // WaitForMultipleObjects while E_PENDING
    AcquireFailed,      // IddCxSwapChainReleaseAndAcquireBuffer
    SurfaceUnavailable, // acquired buffer without a D3D11 texture
    SurfaceMismatch,    // SwapChainMode::ConfirmSurface rejected the surface size
    CopyFailed,         // SharedTextureSlots::CopyFrame
    FinishFailed,       // IddCxSwapChainFinishedProcessingFrame
};

// Callers that look up a monitor's context (ID 42); one throttle per callback.
enum class MonitorCallback : std::uint8_t {
    CommitModes,
    GetDefaultModes,
    QueryTargetModes,
    AssignSwapChain,
    UnassignSwapChain,
    D0Exit,
    Count,
};

// DriverEntry (after WdfDriverCreate succeeded) and the WDFDRIVER cleanup
// callback, never DllMain. A writer that cannot start or register its source
// leaves the driver with OutputDebugStringW only. StopWriter waits a bounded
// time and is idempotent.
bool StartWriter() noexcept;
void StopWriter() noexcept;

void ReportDriverLoaded() noexcept;
void ReportDeviceAddFailed(const wchar_t* step, long status) noexcept;
void ReportAdapterInit(long status) noexcept;
void ReportAdapterInitFinished(long initStatus, bool powered) noexcept;
// instanceId: the device instance ID; empty if it could not be read yet.
void ReportD0Entry(const wchar_t* previousState, const wchar_t* step, ModeSize mode, std::wstring_view instanceId,
                   long status) noexcept;
void ReportD0Exit(const wchar_t* targetState, std::wstring_view instanceId, const wchar_t* monitor,
                  long status) noexcept;
void ReportMonitorArrival(const wchar_t* step, ModeSize mode, std::wstring_view instanceId, long status) noexcept;
void ReportMonitorDeparture(long status) noexcept;
void ReportMissingMonitorContext(MonitorCallback callback, long status) noexcept;
// instance: the canonical (upper-case ASCII) device instance ID.
void ReportSwapChainAssigned(std::string_view instance, ModeSize mode, ModeSize committed, bool replaced) noexcept;
void ReportSwapChainAssignRefused(long status) noexcept;
void ReportSwapChainAssignFailed(const wchar_t* step, long status) noexcept;
// surface: the rejected surface size, set only for SurfaceMismatch.
void ReportSwapChainEnded(SwapChainEnd reason, long result, long generationFailure, ModeSize surface,
                          ModeSize mode, ModeSize committed) noexcept;
void ReportLastFrameCacheUnavailable(long result) noexcept;
void ReportSwapChainUnassigned(bool hadWorker) noexcept;
void ReportSharedTexturesRebuilt(std::uint64_t generation, std::uint32_t width, std::uint32_t height) noexcept;
void ReportFramePipeError(const wchar_t* operation, unsigned long error) noexcept;
void ReportFramePipeClientAttached(std::string_view instance, std::uint64_t generation, std::uint32_t width,
                                   std::uint32_t height) noexcept;
void ReportFramePipeSessionEnded(std::string_view instance, std::uint64_t generation) noexcept;
void ReportModePropertyError(const wchar_t* side, const wchar_t* problem, long status) noexcept;
void ReportModeUnsupported(unsigned long width, unsigned long height, long status) noexcept;
void ReportCommitAccepted(unsigned path, ModeSize mode) noexcept;
void ReportCommitInactive(unsigned path) noexcept;
// mode: the monitor's only mode ({} if the path has no monitor).
void ReportCommitRejected(const wchar_t* reason, unsigned path, std::uint32_t width, std::uint32_t height,
                          ModeSize mode, std::uint32_t vSyncNumerator, std::uint32_t vSyncDenominator,
                          std::uint32_t vSyncDivider, std::uint32_t scanLineOrdering, long status) noexcept;

} // namespace lumaidd::driver::events

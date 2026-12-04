// SPDX-License-Identifier: MS-PL
#define NOMINMAX
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winternl.h>
#include <ntstatus.h>

#include "driver_event_log.h"
#include "device_contract.h"

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cwchar>

namespace lumaidd::driver::events {
namespace {

constexpr wchar_t kSourceName[] = L"LumaIddDriver";
// The WDFDRIVER cleanup waits at most this long for the writer to
// drain and exit; records still queued after it are abandoned. A writer stuck
// in ReportEventW keeps its own module reference, so the DLL is never
// unmapped under it.
constexpr DWORD kDriverEventStopTimeoutMs = 2000;
// Room the writer adds to a sentence for the queue-drop note.
constexpr std::size_t kDropNoteCapacity = 112;

using Sentence = wchar_t[kDriverEventSentenceCapacity];
using Fields = wchar_t[kDriverEventFieldsCapacity];

DriverEventQueue g_queue;
std::atomic<HANDLE> g_signalWake{nullptr}; // Producers borrow it; WDFDRIVER cleanup closes it.
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_abandon{false};
// CreateThread transfers both references to WriteLoop on success. This startup
// storage stays valid under the module reference, even after a stop timeout;
// it is never reused until that consumer has been joined.
struct WriterStart {
    HANDLE waitWake;
    HMODULE module;
};
WriterStart g_writerStart{};

// Only DriverEntry and the WDFDRIVER cleanup touch these.
HANDLE g_thread = nullptr;
bool g_wedged = false; // A writer outlived its stop bound: never start a second consumer.

// Throttle counters (ShouldReportOccurrence).
std::atomic<std::uint64_t> g_missingContext[static_cast<std::size_t>(MonitorCallback::Count)]{};
std::atomic<std::uint64_t> g_rejectedCommits{0};

// _TRUNCATE cuts an overlong text and terminates it. A sized swprintf_s would
// instead invoke the CRT invalid-parameter handler and end the driver host.
template <std::size_t N>
void Format(wchar_t (&buffer)[N], _Printf_format_string_ const wchar_t* format, ...) noexcept
{
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, N, _TRUNCATE, format, args);
    va_end(args);
    buffer[N - 1] = L'\0';
}

unsigned long Hex(long value) noexcept
{
    return static_cast<unsigned long>(value);
}

const wchar_t* Outcome(long status) noexcept
{
    return status >= 0 ? L"succeeded" : L"failed";
}

DriverEventLevel LevelOf(long status) noexcept
{
    return status >= 0 ? DriverEventLevel::Information : DriverEventLevel::Error;
}

struct ModeText {
    wchar_t text[32];
};

ModeText Describe(ModeSize mode) noexcept
{
    ModeText out;
    if (mode.IsSet()) {
        Format(out.text, L"%ux%u @ %u Hz", mode.width, mode.height, kRefreshHz);
    } else {
        Format(out.text, L"none");
    }
    return out;
}

void Emit(Id id, DriverEventLevel level, const wchar_t* sentence, const wchar_t* fields) noexcept
{
    if (!g_queue.TryPush(static_cast<std::uint16_t>(id), level, sentence, fields)) {
        return; // Full (counted for the writer) or no writer.
    }
    if (const HANDLE wake = g_signalWake.load(std::memory_order_acquire)) {
        SetEvent(wake); // Never blocks.
    }
}

WORD EventType(DriverEventLevel level) noexcept
{
    switch (level) {
    case DriverEventLevel::Error:
        return EVENTLOG_ERROR_TYPE;
    case DriverEventLevel::Warning:
        return EVENTLOG_WARNING_TYPE;
    default:
        return EVENTLOG_INFORMATION_TYPE;
    }
}

bool Write(HANDLE source, const DriverEventRecord& record, std::uint64_t drops) noexcept
{
    wchar_t sentence[kDriverEventSentenceCapacity + kDropNoteCapacity];
    if (drops != 0) {
        Format(sentence, L"%ls (%llu earlier LumaIddDriver events were dropped because the event queue was full.)",
            record.sentence.data(), static_cast<unsigned long long>(drops));
    } else {
        Format(sentence, L"%ls", record.sentence.data());
    }
    wchar_t dropped[48];
    Format(dropped, L"queue_dropped=%llu", static_cast<unsigned long long>(drops));
    LPCWSTR strings[]{sentence, record.fields.data(), dropped};
    return ReportEventW(source, EventType(record.level), 0, record.id, nullptr, static_cast<WORD>(ARRAYSIZE(strings)),
        0, strings, nullptr) != FALSE;
}

DWORD WINAPI WriteLoop(void* context) noexcept
{
    const WriterStart start = *static_cast<const WriterStart*>(context);
    // An unregistered source still writes to the Application log (the INF only
    // adds the message file). If even this fails, only OutputDebugStringW remains.
    const HANDLE source = RegisterEventSourceW(nullptr, kSourceName);
    if (!source) {
        g_queue.Close();
    } else {
        const auto write = [source](const DriverEventRecord& record, std::uint64_t drops) noexcept {
            return Write(source, record, drops);
        };
        for (;;) {
            // Read the stop flag first: every record pushed before it was set
            // is then visible to this final drain.
            const bool stopping = g_stopping.load(std::memory_order_acquire);
            while (!g_abandon.load(std::memory_order_acquire) && g_queue.TryWriteNext(write)) {
                // Drain in FIFO order, including after a failed write.
            }
            if (stopping || g_abandon.load(std::memory_order_acquire)) {
                break;
            }
            if (WaitForSingleObject(start.waitWake, INFINITE) != WAIT_OBJECT_0) {
                g_queue.Close();
                break;
            }
        }
        DeregisterEventSource(source);
    }
    CloseHandle(start.waitWake); // Independent of the last producer/cleanup signal.
    // Releases the reference StartWriter took for this thread, after its last use of the DLL.
    FreeLibraryAndExitThread(start.module, 0);
}

void ReportDriverUnloading() noexcept
{
    const unsigned long pid = GetCurrentProcessId();
    Sentence sentence;
    Fields fields;
    Format(sentence, L"LumaIddDriver is unloading from driver host process %lu; this is its last event.", pid);
    Format(fields, L"pid=%lu", pid);
    Emit(Id::DriverUnloading, DriverEventLevel::Information, sentence, fields);
}

const wchar_t* CallbackName(MonitorCallback callback) noexcept
{
    switch (callback) {
    case MonitorCallback::CommitModes:
        return L"IddCx CommitModes";
    case MonitorCallback::GetDefaultModes:
        return L"IddCx GetDefaultDescriptionModes";
    case MonitorCallback::QueryTargetModes:
        return L"IddCx QueryTargetModes";
    case MonitorCallback::AssignSwapChain:
        return L"IddCx AssignSwapChain";
    case MonitorCallback::UnassignSwapChain:
        return L"IddCx UnassignSwapChain";
    case MonitorCallback::D0Exit:
        return L"D0Exit";
    default:
        return L"An unknown callback";
    }
}

struct EndText {
    const wchar_t* name;
    const wchar_t* phrase;
};

EndText DescribeEnd(SwapChainEnd reason) noexcept
{
    switch (reason) {
    case SwapChainEnd::StopRequested:
        return {L"stop_requested", L"a stop was requested"};
    case SwapChainEnd::BindFailed:
        return {L"bind_failed", L"binding the chain to its render adapter failed"};
    case SwapChainEnd::MaintainFailed:
        return {L"maintain_failed", L"rebuilding the shared textures after a Frame Pipe disconnect failed"};
    case SwapChainEnd::WaitFailed:
        return {L"wait_failed", L"waiting for the next surface failed"};
    case SwapChainEnd::AcquireFailed:
        return {L"acquire_failed", L"IddCxSwapChainReleaseAndAcquireBuffer failed"};
    case SwapChainEnd::SurfaceUnavailable:
        return {L"surface_unavailable", L"an acquired buffer had no D3D11 texture"};
    case SwapChainEnd::SurfaceMismatch:
        return {L"surface_mismatch", L"a surface did not match the monitor mode or the latest commit"};
    case SwapChainEnd::CopyFailed:
        return {L"copy_failed", L"copying a frame into the shared textures failed"};
    case SwapChainEnd::FinishFailed:
        return {L"finish_failed", L"IddCxSwapChainFinishedProcessingFrame failed"};
    }
    return {L"unknown", L"of an unknown reason"};
}

} // namespace

bool StartWriter() noexcept
{
    if (g_thread || g_wedged) {
        return false;
    }
    // The writer holds its own reference to this DLL and drops it only as it
    // exits, so a writer that outlives StopWriter's bound never runs unmapped code.
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&g_queue), &module)) {
        g_queue.Close();
        return false;
    }
    const HANDLE signalWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!signalWake) {
        FreeLibrary(module);
        g_queue.Close();
        return false;
    }
    HANDLE waitWake = nullptr;
    const HANDLE process = GetCurrentProcess();
    if (!DuplicateHandle(process, signalWake, process, &waitWake, SYNCHRONIZE, FALSE, 0)) {
        CloseHandle(signalWake);
        FreeLibrary(module);
        g_queue.Close();
        return false;
    }
    g_stopping.store(false, std::memory_order_release);
    g_abandon.store(false, std::memory_order_release);
    g_queue.Open();
    g_writerStart = {waitWake, module};
    g_thread = CreateThread(nullptr, 0, WriteLoop, &g_writerStart, 0, nullptr);
    if (!g_thread) {
        g_queue.Close();
        CloseHandle(waitWake); // No transfer, and neither handle was published to producers.
        CloseHandle(signalWake);
        FreeLibrary(module);
        return false;
    }
    g_signalWake.store(signalWake, std::memory_order_release);
    SetEvent(signalWake); // Cover a push between queue opening and signal-handle publication.
    return true;
}

void StopWriter() noexcept
{
    if (!g_thread) {
        return;
    }
    // Every device, monitor, SwapChain worker and Frame Pipe thread is gone by
    // the WDFDRIVER cleanup, so no producer can race the close below.
    ReportDriverUnloading();
    g_queue.Close();
    g_stopping.store(true, std::memory_order_release);
    const HANDLE signalWake = g_signalWake.exchange(nullptr, std::memory_order_acq_rel);
    SetEvent(signalWake);
    CloseHandle(signalWake); // The worker waits only on its own handle to the same event.
    const DWORD waited = WaitForSingleObject(g_thread, kDriverEventStopTimeoutMs);
    CloseHandle(g_thread);
    g_thread = nullptr;
    if (waited != WAIT_OBJECT_0) {
        // Stuck (e.g. in ReportEventW): abandon remaining records. The worker
        // still owns its wait handle and module reference until it actually exits.
        g_abandon.store(true, std::memory_order_release);
        g_wedged = true;
    }
}

void ReportDriverLoaded() noexcept
{
    const unsigned long pid = GetCurrentProcessId();
    Sentence sentence;
    Fields fields;
    Format(sentence, L"LumaIddDriver was loaded by driver host process %lu.", pid);
    Format(fields, L"pid=%lu", pid);
    Emit(Id::DriverLoaded, DriverEventLevel::Information, sentence, fields);
}

void ReportDeviceAddFailed(const wchar_t* step, long status) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"LumaIddDriver could not add the virtual display device: %ls failed (NTSTATUS 0x%08lX).",
        step, Hex(status));
    Format(fields, L"status=0x%08lX step=\"%ls\"", Hex(status), step);
    Emit(Id::DeviceAddFailed, DriverEventLevel::Error, sentence, fields);
}

void ReportAdapterInit(long status) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"IddCxAdapterInitAsync %ls (NTSTATUS 0x%08lX).", Outcome(status), Hex(status));
    Format(fields, L"status=0x%08lX", Hex(status));
    Emit(Id::AdapterInit, LevelOf(status), sentence, fields);
}

void ReportAdapterInitFinished(long initStatus, bool powered) noexcept
{
    Sentence sentence;
    Fields fields;
    if (initStatus < 0) {
        Format(sentence, L"IddCx adapter initialization failed (NTSTATUS 0x%08lX); no monitor will arrive.",
            Hex(initStatus));
    } else if (!powered) {
        Format(sentence, L"IddCx adapter initialization finished (NTSTATUS 0x%08lX) after the device left D0; "
            L"the monitor arrives at the next D0Entry.", Hex(initStatus));
    } else {
        Format(sentence, L"IddCx adapter initialization finished (NTSTATUS 0x%08lX); the monitor arrives next.",
            Hex(initStatus));
    }
    Format(fields, L"init_status=0x%08lX powered=%d", Hex(initStatus), powered ? 1 : 0);
    Emit(Id::AdapterInitFinished, LevelOf(initStatus), sentence, fields);
}

void ReportD0Entry(const wchar_t* previousState, const wchar_t* step, ModeSize mode, std::wstring_view instanceId,
                   long status) noexcept
{
    const ModeText modeText = Describe(mode);
    Sentence sentence;
    Fields fields;
    Format(sentence, L"D0Entry from %ls %ls (%ls; mode %ls; NTSTATUS 0x%08lX).", previousState, Outcome(status),
        step, modeText.text, Hex(status));
    // The instance ID goes last: a maximal ID is the part that gets cut.
    Format(fields, L"status=0x%08lX previous_state=%ls step=\"%ls\" width=%u height=%u instance=\"%.*ls\"",
        Hex(status), previousState, step, mode.width, mode.height, static_cast<int>(instanceId.size()),
        instanceId.empty() ? L"" : instanceId.data());
    Emit(Id::D0Entry, LevelOf(status), sentence, fields);
}

void ReportD0Exit(const wchar_t* targetState, std::wstring_view instanceId, const wchar_t* monitor,
                  long status) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"D0Exit to %ls %ls (%ls; NTSTATUS 0x%08lX).", targetState, Outcome(status), monitor,
        Hex(status));
    Format(fields, L"status=0x%08lX target_state=%ls monitor=\"%ls\" instance=\"%.*ls\"", Hex(status), targetState,
        monitor, static_cast<int>(instanceId.size()), instanceId.empty() ? L"" : instanceId.data());
    Emit(Id::D0Exit, LevelOf(status), sentence, fields);
}

void ReportMonitorArrival(const wchar_t* step, ModeSize mode, std::wstring_view instanceId, long status) noexcept
{
    Sentence sentence;
    Fields fields;
    if (status >= 0) {
        const ModeText modeText = Describe(mode);
        Format(sentence, L"Monitor arrival succeeded with mode %ls (NTSTATUS 0x%08lX).", modeText.text, Hex(status));
    } else {
        Format(sentence, L"Monitor arrival failed at %ls (NTSTATUS 0x%08lX); no new monitor is exposed.", step,
            Hex(status));
    }
    // The instance ID goes last: a maximal ID is the part that gets cut. An
    // empty view may have no storage, so never hand its null data() to %ls.
    Format(fields, L"status=0x%08lX step=\"%ls\" width=%u height=%u instance=\"%.*ls\"", Hex(status), step,
        mode.width, mode.height, static_cast<int>(instanceId.size()), instanceId.empty() ? L"" : instanceId.data());
    Emit(Id::MonitorArrival, LevelOf(status), sentence, fields);
}

void ReportMonitorDeparture(long status) noexcept
{
    Sentence sentence;
    Fields fields;
    if (status >= 0) {
        Format(sentence, L"IddCxMonitorDeparture succeeded (NTSTATUS 0x%08lX).", Hex(status));
    } else {
        Format(sentence, L"IddCxMonitorDeparture failed (NTSTATUS 0x%08lX); the monitor is kept and no new monitor "
            L"can arrive until it departs.", Hex(status));
    }
    Format(fields, L"status=0x%08lX", Hex(status));
    Emit(Id::MonitorDeparture, LevelOf(status), sentence, fields);
}

void ReportMissingMonitorContext(MonitorCallback callback, long status) noexcept
{
    const auto index = static_cast<std::size_t>(callback);
    if (index >= static_cast<std::size_t>(MonitorCallback::Count)) {
        return;
    }
    const std::uint64_t occurrence = g_missingContext[index].fetch_add(1, std::memory_order_relaxed) + 1;
    if (!ShouldReportOccurrence(occurrence)) {
        return;
    }
    const wchar_t* const name = CallbackName(callback);
    Sentence sentence;
    Fields fields;
    Format(sentence, L"%ls was called for a monitor without a driver context; it fails with NTSTATUS 0x%08lX "
        L"without touching the monitor (occurrence %llu).", name, Hex(status),
        static_cast<unsigned long long>(occurrence));
    const bool assignFailed = callback == MonitorCallback::AssignSwapChain;
    Format(fields, L"callback=\"%ls\" status=0x%08lX occurrence=%llu%ls", name, Hex(status),
        static_cast<unsigned long long>(occurrence), assignFailed ? L" step=\"missing_monitor_context\"" : L"");
    if (assignFailed) {
        // Same occurrence gate as 42. Prefer the assignment failure if only one cell is free.
        Emit(Id::SwapChainAssignFailed, DriverEventLevel::Error, sentence, fields);
    }
    Emit(Id::MissingMonitorContext, DriverEventLevel::Error, sentence, fields);
}

void ReportSwapChainAssigned(std::string_view instance, ModeSize mode, ModeSize committed, bool replaced) noexcept
{
    const ModeText modeText = Describe(mode);
    const ModeText committedText = Describe(committed);
    Sentence sentence;
    Fields fields;
    Format(sentence, L"SwapChain assigned for monitor mode %ls (committed mode %ls)%ls.", modeText.text,
        committedText.text, replaced ? L"; the previous worker was stopped first" : L"");
    Format(fields, L"width=%u height=%u committed_width=%u committed_height=%u replaced=%d instance=\"%.*hs\"",
        mode.width, mode.height, committed.width, committed.height, replaced ? 1 : 0, static_cast<int>(instance.size()),
        instance.empty() ? "" : instance.data());
    Emit(Id::SwapChainAssigned, DriverEventLevel::Information, sentence, fields);
}

void ReportSwapChainAssignRefused(long status) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"SwapChain assignment was refused because the monitor is departing (NTSTATUS 0x%08lX).",
        Hex(status));
    Format(fields, L"status=0x%08lX step=\"departing\"", Hex(status));
    Emit(Id::SwapChainAssignFailed, DriverEventLevel::Error, sentence, fields);
}

void ReportSwapChainAssignFailed(const wchar_t* step, long status) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"SwapChain assignment failed at %ls; the chain is abandoned (NTSTATUS 0x%08lX).", step,
        Hex(status));
    Format(fields, L"status=0x%08lX step=\"%ls\"", Hex(status), step);
    Emit(Id::SwapChainAssignFailed, DriverEventLevel::Error, sentence, fields);
}

void ReportSwapChainEnded(SwapChainEnd reason, long result, long generationFailure, ModeSize surface,
                          ModeSize mode, ModeSize committed) noexcept
{
    const EndText end = DescribeEnd(reason);
    Fields fields;
    Format(fields, L"reason=%ls hr=0x%08lX generation_failure=0x%08lX surface_width=%u surface_height=%u width=%u "
        L"height=%u committed_width=%u committed_height=%u", end.name, Hex(result), Hex(generationFailure),
        surface.width, surface.height, mode.width, mode.height, committed.width, committed.height);
    Sentence sentence;
    if (reason == SwapChainEnd::StopRequested && generationFailure >= 0) {
        Format(sentence, L"SwapChain worker stopped on request; the chain was released.");
        Emit(Id::SwapChainStopped, DriverEventLevel::Information, sentence, fields);
        return;
    }
    wchar_t detail[128] = L"";
    if (reason == SwapChainEnd::SurfaceMismatch) {
        const ModeText modeText = Describe(mode);
        const ModeText committedText = Describe(committed);
        Format(detail, L"surface %ux%u, monitor mode %ls, committed mode %ls; ", surface.width, surface.height,
            modeText.text, committedText.text);
    }
    wchar_t generation[96] = L"";
    if (generationFailure < 0) {
        Format(generation, L" Creating a shared texture generation failed first (HRESULT 0x%08lX).",
            Hex(generationFailure));
    }
    Format(sentence, L"SwapChain worker ended because %ls (%lsHRESULT 0x%08lX).%ls", end.phrase, detail, Hex(result),
        generation);
    Emit(Id::SwapChainFailed, DriverEventLevel::Error, sentence, fields);
}

void ReportLastFrameCacheUnavailable(long result) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"The SwapChain's last-frame cache was unavailable (HRESULT 0x%08lX); generations rebuilt after "
        L"a disconnect started without a frame.", Hex(result));
    Format(fields, L"hr=0x%08lX", Hex(result));
    Emit(Id::LastFrameCacheUnavailable, DriverEventLevel::Warning, sentence, fields);
}

void ReportSwapChainUnassigned(bool hadWorker) noexcept
{
    Sentence sentence;
    Fields fields;
    if (hadWorker) {
        Format(sentence, L"SwapChain unassigned; its worker was stopped and its shared textures released.");
    } else {
        Format(sentence, L"SwapChain unassigned; no worker was running.");
    }
    Format(fields, L"had_worker=%d", hadWorker ? 1 : 0);
    Emit(Id::SwapChainUnassigned, DriverEventLevel::Information, sentence, fields);
}

void ReportSharedTexturesRebuilt(std::uint64_t generation, std::uint32_t width, std::uint32_t height) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"Shared texture generation %llu was rebuilt at %ux%u after a Frame Pipe disconnect.",
        static_cast<unsigned long long>(generation), width, height);
    Format(fields, L"generation=%llu width=%u height=%u", static_cast<unsigned long long>(generation), width, height);
    Emit(Id::SharedTexturesRebuilt, DriverEventLevel::Information, sentence, fields);
}

void ReportFramePipeError(const wchar_t* operation, unsigned long error) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"Frame Pipe operation %ls failed (Win32 %lu).", operation, error);
    Format(fields, L"operation=\"%ls\" win32=%lu", operation, error);
    Emit(Id::FramePipeError, DriverEventLevel::Error, sentence, fields);
}

void ReportFramePipeClientAttached(std::string_view instance, std::uint64_t generation, std::uint32_t width,
                                   std::uint32_t height) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"A Frame Pipe client attached to shared texture generation %llu (%ux%u).",
        static_cast<unsigned long long>(generation), width, height);
    Format(fields, L"generation=%llu width=%u height=%u instance=\"%.*hs\"",
        static_cast<unsigned long long>(generation), width, height, static_cast<int>(instance.size()),
        instance.empty() ? "" : instance.data());
    Emit(Id::FramePipeClientAttached, DriverEventLevel::Information, sentence, fields);
}

void ReportFramePipeSessionEnded(std::string_view instance, std::uint64_t generation) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"The Frame Pipe session on shared texture generation %llu ended; the generation was "
        L"invalidated and will be rebuilt.", static_cast<unsigned long long>(generation));
    Format(fields, L"generation=%llu instance=\"%.*hs\"", static_cast<unsigned long long>(generation),
        static_cast<int>(instance.size()), instance.empty() ? "" : instance.data());
    Emit(Id::FramePipeSessionEnded, DriverEventLevel::Information, sentence, fields);
}

void ReportModePropertyError(const wchar_t* side, const wchar_t* problem, long status) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"The %ls creation property %ls (NTSTATUS 0x%08lX); no display mode is exposed.", side, problem,
        Hex(status));
    Format(fields, L"status=0x%08lX side=%ls problem=\"%ls\"", Hex(status), side, problem);
    Emit(Id::ModeProperty, DriverEventLevel::Error, sentence, fields);
}

void ReportModeUnsupported(unsigned long width, unsigned long height, long status) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"The mode %lux%lu is unsupported (each side 1..%u); no display mode is exposed.", width, height,
        kMaxModeSide);
    Format(fields, L"status=0x%08lX width=%lu height=%lu", Hex(status), width, height);
    Emit(Id::ModeProperty, DriverEventLevel::Error, sentence, fields);
}

void ReportCommitAccepted(unsigned path, ModeSize mode) noexcept
{
    const ModeText modeText = Describe(mode);
    Sentence sentence;
    Fields fields;
    Format(sentence, L"CommitModes path %u committed mode %ls.", path, modeText.text);
    Format(fields, L"path=%u active=1 width=%u height=%u", path, mode.width, mode.height);
    Emit(Id::CommitModesAccepted, DriverEventLevel::Information, sentence, fields);
}

void ReportCommitInactive(unsigned path) noexcept
{
    Sentence sentence;
    Fields fields;
    Format(sentence, L"CommitModes path %u is inactive; the committed mode was cleared.", path);
    Format(fields, L"path=%u active=0", path);
    Emit(Id::CommitModesAccepted, DriverEventLevel::Information, sentence, fields);
}

void ReportCommitRejected(const wchar_t* reason, unsigned path, std::uint32_t width, std::uint32_t height,
                          ModeSize mode, std::uint32_t vSyncNumerator, std::uint32_t vSyncDenominator,
                          std::uint32_t vSyncDivider, std::uint32_t scanLineOrdering, long status) noexcept
{
    const std::uint64_t occurrence = g_rejectedCommits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!ShouldReportOccurrence(occurrence)) {
        return;
    }
    Sentence sentence;
    Fields fields;
    Format(sentence, L"CommitModes rejected path %u: %ls (active %ux%u, monitor mode %ux%u, vSync %u/%u, divider %u, "
        L"scanline ordering %u; NTSTATUS 0x%08lX, occurrence %llu).", path, reason, width, height, mode.width,
        mode.height, vSyncNumerator, vSyncDenominator, vSyncDivider, scanLineOrdering, Hex(status),
        static_cast<unsigned long long>(occurrence));
    Format(fields, L"status=0x%08lX path=%u width=%u height=%u mode_width=%u mode_height=%u vsync_numerator=%u "
        L"vsync_denominator=%u vsync_divider=%u scanline_ordering=%u occurrence=%llu", Hex(status), path, width,
        height, mode.width, mode.height, vSyncNumerator, vSyncDenominator, vSyncDivider, scanLineOrdering,
        static_cast<unsigned long long>(occurrence));
    Emit(Id::CommitModesRejected, DriverEventLevel::Error, sentence, fields);
}

} // namespace lumaidd::driver::events

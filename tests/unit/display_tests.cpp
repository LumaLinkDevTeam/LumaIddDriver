// SPDX-License-Identifier: MS-PL
// Display lookup and in-place rotation. DEVMODE assembly, read-back interpretation
// and the write/restore decisions run against a fake GDI source; the entry points
// are only called with invalid arguments or an already signalled stop, so no CCD
// query and no display write happens.
#include "lumaidd/client/display.hpp"

#include <cfgmgr32.h>

#include "test_assert.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace {
namespace client = lumaidd::client;
namespace detail = lumaidd::client::detail;
using client::DisplayRotation;
using client::DisplaySettings;
using client::RestoreCode;
using client::RotationCode;
using client::SelectionCode;
using client::SelectionStage;

constexpr UINT kPortraitWidth = 1668;
constexpr UINT kPortraitHeight = 2420;
constexpr std::wstring_view kInstanceId = L"SWD\\TestEnumerator\\MixedCase&1";
constexpr DisplaySettings kTurned90{2420, 1668, 60, DMDO_90};
constexpr DisplaySettings kTurned270{2420, 1668, 60, DMDO_270};

struct StopEvent {
    HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~StopEvent() { if (handle) CloseHandle(handle); }
};

// One portrait GDI source. A successful write leaves exactly the requested
// settings unless an effect overrides them; a failed write changes nothing unless
// an effect says otherwise. Bit i of failedReads fails read i.
class FakeSource final : public detail::RotationSource {
public:
    DisplaySettings current{kPortraitWidth, kPortraitHeight, 60, DMDO_DEFAULT};
    std::array<LONG, 2> results{DISP_CHANGE_SUCCESSFUL, DISP_CHANGE_SUCCESSFUL};
    std::array<std::optional<DisplaySettings>, 2> effects{};
    unsigned failedReads{};
    HANDLE stopEvent{};
    unsigned stopAtRead = ~0u;
    unsigned stopAtApply = ~0u;
    std::array<DEVMODEW, 2> written{};
    unsigned reads{};
    unsigned applies{};

    bool ReadCurrent(DisplaySettings& settings, LONG& error) noexcept override
    {
        if (reads == stopAtRead) SetEvent(stopEvent);
        const bool fail = ((failedReads >> reads) & 1u) != 0;
        ++reads;
        if (fail) {
            error = ERROR_GEN_FAILURE;
            return false;
        }
        settings = current;
        return true;
    }
    LONG Apply(const DEVMODEW& mode) noexcept override
    {
        if (applies >= written.size()) return DISP_CHANGE_FAILED;
        if (applies == stopAtApply) SetEvent(stopEvent);
        written[applies] = mode;
        const LONG result = results[applies];
        if (effects[applies]) {
            current = *effects[applies];
        } else if (result == DISP_CHANGE_SUCCESSFUL) {
            current = {mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency, mode.dmDisplayOrientation};
        }
        ++applies;
        return result;
    }
};

class FakeGuard final : public client::SelectionGuard {
public:
    HRESULT hr = S_OK;
    unsigned calls{};
    HANDLE stopOnCheck{}; // signalled during a successful probe if set
    HRESULT Check() noexcept override
    {
        ++calls;
        if (stopOnCheck) SetEvent(stopOnCheck);
        return hr;
    }
};

client::RotationResult Run(FakeSource& source, DisplayRotation rotation, HANDLE stop, FakeGuard* guard = nullptr)
{
    return detail::RotateSource(source, kPortraitWidth, kPortraitHeight, rotation, stop, guard);
}

bool Wrote(const DEVMODEW& mode, DWORD width, DWORD height, DWORD orientation)
{
    return mode.dmPelsWidth == width && mode.dmPelsHeight == height && mode.dmDisplayOrientation == orientation;
}

int Mappings()
{
    struct Case { std::uint16_t degrees; DWORD dmdo; DisplayRotation rotation; };
    const std::array cases{Case{0, DMDO_DEFAULT, DisplayRotation::Identity}, Case{90, DMDO_90, DisplayRotation::Rotate90},
                           Case{180, DMDO_180, DisplayRotation::Rotate180}, Case{270, DMDO_270, DisplayRotation::Rotate270}};
    for (const auto& test : cases) {
        LUMAIDD_TEST_ASSERT(client::RotationFromDegrees(test.degrees) == test.rotation);
        LUMAIDD_TEST_ASSERT(client::RotationDegrees(test.rotation) == test.degrees);
        LUMAIDD_TEST_ASSERT(detail::RotationFromDmdo(test.dmdo) == test.rotation);
        LUMAIDD_TEST_ASSERT(static_cast<DWORD>(test.rotation) == test.dmdo);
    }
    for (const std::uint32_t degrees : {1u, 45u, 89u, 91u, 360u, 450u, 0xFFFF'FFFFu})
        LUMAIDD_TEST_ASSERT(!client::RotationFromDegrees(degrees));
    LUMAIDD_TEST_ASSERT(!detail::RotationFromDmdo(4) && !detail::RotationFromDmdo(0xFFFF'FFFFu));
    LUMAIDD_TEST_ASSERT(client::RotationDegrees(static_cast<DisplayRotation>(4)) == UINT16_MAX);
    return EXIT_SUCCESS;
}

int DevmodeAssembly()
{
    using detail::BuildRotationMode;
    using detail::RotatedSize;
    for (const auto rotation : {DisplayRotation::Identity, DisplayRotation::Rotate180}) {
        const auto size = RotatedSize(kPortraitWidth, kPortraitHeight, rotation);
        LUMAIDD_TEST_ASSERT(size.width == kPortraitWidth && size.height == kPortraitHeight);
    }
    for (const auto rotation : {DisplayRotation::Rotate90, DisplayRotation::Rotate270}) {
        const auto size = RotatedSize(kPortraitWidth, kPortraitHeight, rotation);
        LUMAIDD_TEST_ASSERT(size.width == kPortraitHeight && size.height == kPortraitWidth);
    }

    // 1668x2420 orient=0 is turned by requesting 2420x1668 orient=90.
    constexpr DWORD fields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION;
    const auto turned = BuildRotationMode(kPortraitWidth, kPortraitHeight, DisplayRotation::Rotate90);
    LUMAIDD_TEST_ASSERT(turned.dmSize == static_cast<WORD>(sizeof(DEVMODEW)) && turned.dmDriverExtra == 0);
    LUMAIDD_TEST_ASSERT(turned.dmFields == fields && detail::kRotationFields == fields);
    LUMAIDD_TEST_ASSERT(turned.dmDisplayFrequency == 60 && Wrote(turned, 2420, 1668, DMDO_90));
    // No position: Windows re-lays out the turned desktop beside its neighbours.
    LUMAIDD_TEST_ASSERT((turned.dmFields & DM_POSITION) == 0 && turned.dmPosition.x == 0 && turned.dmPosition.y == 0);
    LUMAIDD_TEST_ASSERT(Wrote(BuildRotationMode(kPortraitWidth, kPortraitHeight, DisplayRotation::Identity), 1668, 2420, DMDO_DEFAULT));
    LUMAIDD_TEST_ASSERT(Wrote(BuildRotationMode(kPortraitWidth, kPortraitHeight, DisplayRotation::Rotate180), 1668, 2420, DMDO_180));
    LUMAIDD_TEST_ASSERT(Wrote(BuildRotationMode(kPortraitWidth, kPortraitHeight, DisplayRotation::Rotate270), 2420, 1668, DMDO_270));
    LUMAIDD_TEST_ASSERT(Wrote(BuildRotationMode(2420, 1668, DisplayRotation::Rotate90), 1668, 2420, DMDO_90));
    return EXIT_SUCCESS;
}

int ReadbackInterpretation()
{
    const auto interpret = [](DisplaySettings settings) {
        return detail::SessionRotation(settings, kPortraitWidth, kPortraitHeight);
    };
    LUMAIDD_TEST_ASSERT(interpret({1668, 2420, 60, DMDO_DEFAULT}) == DisplayRotation::Identity);
    LUMAIDD_TEST_ASSERT(interpret(kTurned90) == DisplayRotation::Rotate90);
    LUMAIDD_TEST_ASSERT(interpret(kTurned270) == DisplayRotation::Rotate270);
    LUMAIDD_TEST_ASSERT(interpret({1668, 2420, 60, DMDO_180}) == DisplayRotation::Rotate180);
    // The size must turn with the orientation; another mode, rate or value is not this session's.
    LUMAIDD_TEST_ASSERT(!interpret({1668, 2420, 60, DMDO_90}));
    LUMAIDD_TEST_ASSERT(!interpret({2420, 1668, 60, DMDO_DEFAULT}));
    LUMAIDD_TEST_ASSERT(!interpret({2420, 1668, 60, DMDO_180}));
    LUMAIDD_TEST_ASSERT(!interpret({1668, 2420, 59, DMDO_DEFAULT}) && !interpret({1668, 2420, 0, DMDO_DEFAULT}));
    LUMAIDD_TEST_ASSERT(!interpret({1668, 2420, 60, 4}) && !interpret({}));
    return EXIT_SUCCESS;
}

int RotateAndConfirm()
{
    StopEvent stop;
    LUMAIDD_TEST_ASSERT(stop.handle != nullptr);
    FakeSource source;
    FakeGuard guard;
    const auto turned = Run(source, DisplayRotation::Rotate90, stop.handle, &guard);
    LUMAIDD_TEST_ASSERT(turned.code == RotationCode::Ok && turned.nativeCode == 0 && turned.restore == RestoreCode::NotNeeded);
    LUMAIDD_TEST_ASSERT(turned.requested == DisplayRotation::Rotate90 && turned.previous == DisplayRotation::Identity &&
                        turned.actual == DisplayRotation::Rotate90);
    LUMAIDD_TEST_ASSERT(turned.applied && turned.changeResult == DISP_CHANGE_SUCCESSFUL && turned.applyDuration.count() >= 0);
    LUMAIDD_TEST_ASSERT(turned.before && turned.before->width == 1668 && turned.before->orientation == DMDO_DEFAULT);
    LUMAIDD_TEST_ASSERT(turned.after && turned.after->width == 2420 && turned.after->orientation == DMDO_90);
    LUMAIDD_TEST_ASSERT(!turned.restored && turned.restoreDuration.count() == 0 && turned.restoreResult == DISP_CHANGE_SUCCESSFUL);
    LUMAIDD_TEST_ASSERT(turned.totalDuration.count() == 0); // left to SetDisplayRotation
    LUMAIDD_TEST_ASSERT(source.applies == 1 && source.reads == 2 && guard.calls == 1 && Wrote(source.written[0], 2420, 1668, DMDO_90));

    const auto back = Run(source, DisplayRotation::Identity, stop.handle, &guard);
    LUMAIDD_TEST_ASSERT(back.code == RotationCode::Ok && back.previous == DisplayRotation::Rotate90 && back.actual == DisplayRotation::Identity);
    LUMAIDD_TEST_ASSERT(source.applies == 2 && guard.calls == 2 && Wrote(source.written[1], 1668, 2420, DMDO_DEFAULT));

    // Already in effect: no guard probe and no write.
    source.applies = source.reads = guard.calls = 0;
    const auto confirmed = Run(source, DisplayRotation::Identity, stop.handle, &guard);
    LUMAIDD_TEST_ASSERT(confirmed.code == RotationCode::Ok && !confirmed.applied && confirmed.restore == RestoreCode::NotNeeded);
    LUMAIDD_TEST_ASSERT(confirmed.previous == DisplayRotation::Identity && confirmed.actual == DisplayRotation::Identity && !confirmed.after);
    LUMAIDD_TEST_ASSERT(source.applies == 0 && source.reads == 1 && guard.calls == 0);

    // 90 -> 270 keeps the turned desktop size.
    source.current = kTurned90;
    const auto flipped = Run(source, DisplayRotation::Rotate270, stop.handle, &guard);
    LUMAIDD_TEST_ASSERT(flipped.code == RotationCode::Ok && flipped.previous == DisplayRotation::Rotate90 &&
                        flipped.actual == DisplayRotation::Rotate270 && Wrote(source.written[0], 2420, 1668, DMDO_270));
    return EXIT_SUCCESS;
}

int NothingWritten()
{
    StopEvent stop;
    LUMAIDD_TEST_ASSERT(stop.handle != nullptr);
    FakeSource unreadable;
    unreadable.failedReads = 0b1;
    const auto unreadableResult = Run(unreadable, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(unreadableResult.code == RotationCode::ReadFailed && unreadableResult.nativeCode == ERROR_GEN_FAILURE &&
                        unreadableResult.restore == RestoreCode::Kept && !unreadableResult.applied &&
                        !unreadableResult.before && unreadable.applies == 0);

    // A landscape mode on a portrait session: not ours to turn.
    FakeSource other;
    other.current = {2420, 1668, 60, DMDO_DEFAULT};
    const auto mode = Run(other, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(mode.code == RotationCode::UnexpectedMode && mode.nativeCode == ERROR_INVALID_DATA &&
                        mode.restore == RestoreCode::Kept && !mode.applied && mode.before && !mode.previous &&
                        other.applies == 0);

    FakeSource source;
    FakeGuard guard;
    guard.hr = HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE);
    const auto lost = Run(source, DisplayRotation::Rotate90, stop.handle, &guard);
    LUMAIDD_TEST_ASSERT(lost.code == RotationCode::LeaseLost && lost.nativeCode == guard.hr && lost.restore == RestoreCode::Kept &&
                        !lost.applied && lost.previous == DisplayRotation::Identity && source.applies == 0 && guard.calls == 1);

    // An unwaitable stop handle is reported as such, before any write.
    guard.hr = S_OK;
    guard.calls = 0;
    const auto unwaitable = Run(source, DisplayRotation::Rotate90, nullptr, &guard);
    LUMAIDD_TEST_ASSERT(unwaitable.code == RotationCode::WaitFailed && unwaitable.nativeCode == ERROR_INVALID_HANDLE &&
                        unwaitable.restore == RestoreCode::Kept && !unwaitable.applied && source.applies == 0 &&
                        guard.calls == 0);

    LUMAIDD_TEST_ASSERT(SetEvent(stop.handle));
    const auto cancelled = Run(source, DisplayRotation::Rotate90, stop.handle, &guard);
    LUMAIDD_TEST_ASSERT(cancelled.code == RotationCode::Cancelled && cancelled.nativeCode == ERROR_CANCELLED &&
                        cancelled.restore == RestoreCode::Kept && !cancelled.applied && source.applies == 0 && guard.calls == 0);
    // A rotation already in effect needs no write, so a stop doesn't fail the confirmation.
    const auto confirmed = Run(source, DisplayRotation::Identity, stop.handle, &guard);
    LUMAIDD_TEST_ASSERT(confirmed.code == RotationCode::Ok && !confirmed.applied && source.applies == 0);
    return EXIT_SUCCESS;
}

int FailedWrites()
{
    StopEvent stop;
    LUMAIDD_TEST_ASSERT(stop.handle != nullptr);
    // Rejected with no effect: the previous rotation is read back, nothing to restore.
    FakeSource rejected;
    rejected.results[0] = DISP_CHANGE_BADMODE;
    const auto bad = Run(rejected, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(bad.code == RotationCode::ApplyFailed && bad.nativeCode == DISP_CHANGE_BADMODE &&
                        bad.changeResult == DISP_CHANGE_BADMODE && bad.applied);
    LUMAIDD_TEST_ASSERT(bad.restore == RestoreCode::Kept && bad.actual == DisplayRotation::Identity &&
                        rejected.applies == 1 && rejected.reads == 2);

    // Reported success without effect.
    FakeSource ignored;
    ignored.effects[0] = ignored.current;
    const auto same = Run(ignored, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(same.code == RotationCode::ReadbackMismatch && same.nativeCode == ERROR_INVALID_DATA &&
                        same.actual == DisplayRotation::Identity && same.restore == RestoreCode::Kept && ignored.applies == 1);

    // Another rotation took effect: one restore write of the previous one, confirmed.
    FakeSource wrong;
    wrong.effects[0] = kTurned270;
    const auto turned = Run(wrong, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(turned.code == RotationCode::ReadbackMismatch && turned.actual == DisplayRotation::Rotate270 &&
                        turned.restore == RestoreCode::Restored && turned.restored == DisplayRotation::Identity);
    LUMAIDD_TEST_ASSERT(turned.restoreResult == DISP_CHANGE_SUCCESSFUL && wrong.applies == 2 && wrong.reads == 3 &&
                        Wrote(wrong.written[1], 1668, 2420, DMDO_DEFAULT));

    // A failed call with a partial effect (here a mode change) is undone too.
    FakeSource partial;
    partial.results[0] = DISP_CHANGE_FAILED;
    partial.effects[0] = DisplaySettings{2420, 1668, 60, DMDO_DEFAULT};
    const auto half = Run(partial, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(half.code == RotationCode::ApplyFailed && half.nativeCode == DISP_CHANGE_FAILED && half.after &&
                        !half.actual && half.restore == RestoreCode::Restored && partial.applies == 2);

    // Unreadable after a successful call: the state is unknown, so restore.
    FakeSource blind;
    blind.failedReads = 0b010;
    const auto unknown = Run(blind, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(unknown.code == RotationCode::ReadbackMismatch && unknown.nativeCode == ERROR_GEN_FAILURE &&
                        !unknown.after && !unknown.actual && unknown.restore == RestoreCode::Restored &&
                        unknown.restored == DisplayRotation::Identity && blind.applies == 2 && blind.reads == 3);

    // The restore is rejected, accepted without effect, or unreadable: unknown.
    FakeSource stuck;
    stuck.effects[0] = kTurned270;
    stuck.results[1] = DISP_CHANGE_FAILED;
    const auto rejectedRestore = Run(stuck, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(rejectedRestore.code == RotationCode::ReadbackMismatch && rejectedRestore.restore == RestoreCode::Failed &&
                        rejectedRestore.restoreResult == DISP_CHANGE_FAILED && rejectedRestore.restored == DisplayRotation::Rotate270);
    FakeSource stale;
    stale.effects[0] = stale.effects[1] = kTurned270;
    const auto staleRestore = Run(stale, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(staleRestore.restore == RestoreCode::Failed && staleRestore.restoreResult == DISP_CHANGE_SUCCESSFUL &&
                        staleRestore.restored == DisplayRotation::Rotate270);
    FakeSource unconfirmed;
    unconfirmed.effects[0] = kTurned270;
    unconfirmed.failedReads = 0b100;
    const auto unread = Run(unconfirmed, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(unread.restore == RestoreCode::Failed && unread.restoreResult == DISP_CHANGE_SUCCESSFUL &&
                        !unread.restored && unconfirmed.current.orientation == DMDO_DEFAULT);
    return EXIT_SUCCESS;
}

int StopAroundWrite()
{
    StopEvent stop;
    LUMAIDD_TEST_ASSERT(stop.handle != nullptr);
    // The blocking call completes; the owner is stopping, so no read-back or restore.
    FakeSource source;
    source.stopEvent = stop.handle;
    source.stopAtApply = 0;
    FakeGuard guard;
    const auto stopped = Run(source, DisplayRotation::Rotate90, stop.handle, &guard);
    LUMAIDD_TEST_ASSERT(stopped.code == RotationCode::Cancelled && stopped.nativeCode == ERROR_CANCELLED && stopped.applied &&
                        stopped.changeResult == DISP_CHANGE_SUCCESSFUL && stopped.restore == RestoreCode::Skipped);
    LUMAIDD_TEST_ASSERT(!stopped.after && !stopped.actual && source.applies == 1 && source.reads == 1 && guard.calls == 1);

    // Stop between a failed write and its restore: the failure stands, the restore is skipped.
    LUMAIDD_TEST_ASSERT(ResetEvent(stop.handle));
    FakeSource failing;
    failing.stopEvent = stop.handle;
    failing.stopAtRead = 1;
    failing.effects[0] = kTurned270;
    const auto skipped = Run(failing, DisplayRotation::Rotate90, stop.handle);
    LUMAIDD_TEST_ASSERT(skipped.code == RotationCode::ReadbackMismatch && skipped.actual == DisplayRotation::Rotate270 &&
                        skipped.restore == RestoreCode::Skipped && !skipped.restored && failing.applies == 1);
    return EXIT_SUCCESS;
}

int EntryArguments()
{
    StopEvent stop;
    LUMAIDD_TEST_ASSERT(stop.handle != nullptr);
    const auto invalid = [&stop](std::wstring_view id, UINT width, UINT height, DisplayRotation rotation) {
        const auto result = client::SetDisplayRotation(id, width, height, rotation, stop.handle);
        return result.code == RotationCode::InvalidArgument && result.nativeCode == ERROR_INVALID_PARAMETER &&
               result.restore == RestoreCode::Kept && !result.applied && result.requested == rotation;
    };
    const std::wstring tooLong(MAX_DEVICE_ID_LEN + 1, L'A');
    LUMAIDD_TEST_ASSERT(invalid(L"", kPortraitWidth, kPortraitHeight, DisplayRotation::Rotate90));
    LUMAIDD_TEST_ASSERT(invalid(std::wstring_view{L"A\0B", 3}, kPortraitWidth, kPortraitHeight, DisplayRotation::Rotate90));
    LUMAIDD_TEST_ASSERT(invalid(tooLong, kPortraitWidth, kPortraitHeight, DisplayRotation::Rotate90));
    LUMAIDD_TEST_ASSERT(invalid(kInstanceId, 0, kPortraitHeight, DisplayRotation::Rotate90));
    LUMAIDD_TEST_ASSERT(invalid(kInstanceId, kPortraitWidth, 0, DisplayRotation::Rotate90));
    LUMAIDD_TEST_ASSERT(invalid(kInstanceId, kPortraitWidth, kPortraitHeight, static_cast<DisplayRotation>(4)));

    // The lookups reject the same instance IDs without a topology query.
    std::wstring name = L"stale";
    for (const std::wstring_view id : {std::wstring_view{}, std::wstring_view{L"A\0B", 3}, std::wstring_view{tooLong}}) {
        const auto selected = client::SelectDisplayMode(id, kPortraitWidth, kPortraitHeight, stop.handle);
        LUMAIDD_TEST_ASSERT(selected.code == SelectionCode::QueryFailed && selected.nativeCode == ERROR_INVALID_DATA &&
                            selected.stage == SelectionStage::ActiveQuery);
        const auto found = client::FindDisplay(id, name, stop.handle);
        LUMAIDD_TEST_ASSERT(found.code == SelectionCode::QueryFailed && found.nativeCode == ERROR_INVALID_DATA &&
                            found.stage == SelectionStage::ActiveQuery && name.empty());
        name = L"stale";
    }

    // Already stopped: cancelled before any topology query; both cancellation adapters.
    LUMAIDD_TEST_ASSERT(SetEvent(stop.handle));
    const auto cancelled = client::SetDisplayRotation(kInstanceId, kPortraitWidth, kPortraitHeight, DisplayRotation::Rotate90,
                                                      stop.handle);
    LUMAIDD_TEST_ASSERT(cancelled.code == RotationCode::Cancelled && cancelled.nativeCode == ERROR_CANCELLED &&
                        cancelled.lookup.code == SelectionCode::Cancelled && cancelled.restore == RestoreCode::Kept &&
                        !cancelled.applied && cancelled.totalDuration.count() >= 0);
    std::stop_source stopped;
    stopped.request_stop();
    const auto token = client::SetDisplayRotation(kInstanceId, kPortraitWidth, kPortraitHeight, DisplayRotation::Rotate90,
                                                  stopped.get_token());
    LUMAIDD_TEST_ASSERT(token.code == RotationCode::Cancelled && !token.applied && token.restore == RestoreCode::Kept);

    const auto selection = client::SelectDisplayMode(kInstanceId, kPortraitWidth, kPortraitHeight, stop.handle);
    LUMAIDD_TEST_ASSERT(selection.code == SelectionCode::Cancelled && selection.stage != SelectionStage::ConfirmedReadback);
    LUMAIDD_TEST_ASSERT(client::SelectDisplayMode(kInstanceId, kPortraitWidth, kPortraitHeight, stopped.get_token()).code ==
                        SelectionCode::Cancelled);
    name = L"stale";
    LUMAIDD_TEST_ASSERT(client::FindDisplay(kInstanceId, name, stop.handle).code == SelectionCode::Cancelled && name.empty());
    LUMAIDD_TEST_ASSERT(client::FindDisplay(kInstanceId, name, stopped.get_token()).code == SelectionCode::Cancelled);
    return EXIT_SUCCESS;
}

// Only a liveness probe advances time. No sleeps, CCD or real service.
class TimedGuard final : public client::SelectionGuard {
public:
    using Clock = detail::SelectionClock;
    inline static Clock::time_point time{};
    HRESULT hr = S_OK;
    unsigned calls{};
    HRESULT Check() noexcept override
    {
        ++calls;
        time += std::chrono::milliseconds(2);
        return hr;
    }
    static Clock::time_point Now() noexcept { return time; }
};

int FinishConfirmation()
{
    StopEvent stop;
    LUMAIDD_TEST_ASSERT(stop.handle != nullptr);
    TimedGuard guard;
    const auto deadline = TimedGuard::Clock::time_point{} + std::chrono::seconds(10);
    TimedGuard::time = deadline - std::chrono::milliseconds(3);
    const auto timely = detail::FinishConfirmation(stop.handle, &guard, deadline, TimedGuard::Now);
    LUMAIDD_TEST_ASSERT(timely.code == SelectionCode::Ok && timely.stage == SelectionStage::None && guard.calls == 1);
    // Now 1 ms remains, and the same successful Check takes 2 ms.
    const auto late = detail::FinishConfirmation(stop.handle, &guard, deadline, TimedGuard::Now);
    LUMAIDD_TEST_ASSERT(late.code == SelectionCode::ConfirmationTimeout && late.nativeCode == ERROR_TIMEOUT &&
                        guard.calls == 2);
    // Already expired: no probe at all.
    const auto expired = detail::FinishConfirmation(stop.handle, &guard, deadline, TimedGuard::Now);
    LUMAIDD_TEST_ASSERT(expired.code == SelectionCode::ConfirmationTimeout && guard.calls == 2);

    TimedGuard::time = deadline - std::chrono::milliseconds(1);
    guard.hr = HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE);
    const auto lost = detail::FinishConfirmation(stop.handle, &guard, deadline, TimedGuard::Now);
    LUMAIDD_TEST_ASSERT(lost.code == SelectionCode::LeaseLost && lost.nativeCode == guard.hr && guard.calls == 3);

    // A timely confirmation followed by a stop: Cancelled, marked as already confirmed.
    TimedGuard::time = deadline - std::chrono::milliseconds(1);
    LUMAIDD_TEST_ASSERT(SetEvent(stop.handle));
    const auto confirmedStop = detail::FinishConfirmation(stop.handle, nullptr, deadline, TimedGuard::Now);
    LUMAIDD_TEST_ASSERT(confirmedStop.code == SelectionCode::Cancelled && confirmedStop.nativeCode == ERROR_CANCELLED &&
                        confirmedStop.stage == SelectionStage::ConfirmedReadback);
    // The same stop after the deadline is a timeout.
    TimedGuard::time = deadline;
    const auto lateStop = detail::FinishConfirmation(stop.handle, nullptr, deadline, TimedGuard::Now);
    LUMAIDD_TEST_ASSERT(lateStop.code == SelectionCode::ConfirmationTimeout);

    // A stop raised during a successful probe is still seen.
    LUMAIDD_TEST_ASSERT(ResetEvent(stop.handle));
    FakeGuard stopping;
    stopping.stopOnCheck = stop.handle;
    TimedGuard::time = deadline - std::chrono::seconds(1);
    const auto probeStop = detail::FinishConfirmation(stop.handle, &stopping, deadline, TimedGuard::Now);
    LUMAIDD_TEST_ASSERT(probeStop.code == SelectionCode::Cancelled && probeStop.stage == SelectionStage::ConfirmedReadback &&
                        stopping.calls == 1);

    // An unwaitable stop handle is not a confirmation.
    const auto unwaitable = detail::FinishConfirmation(nullptr, nullptr, deadline, TimedGuard::Now);
    LUMAIDD_TEST_ASSERT(unwaitable.code == SelectionCode::WaitFailed && unwaitable.nativeCode == ERROR_INVALID_HANDLE);
    return EXIT_SUCCESS;
}

int OwnershipDiagnostics()
{
    using detail::CombineOwnership;
    using detail::OwnershipProbe;
    const OwnershipProbe miss{}; // An unrelated screen with a complete, non-matching ancestry.
    const OwnershipProbe denied{{SelectionCode::QueryFailed, ERROR_ACCESS_DENIED}};
    const OwnershipProbe invalid{{SelectionCode::QueryFailed, ERROR_INVALID_DATA}};
    const OwnershipProbe proven{{}, true};
    const OwnershipProbe stopped{{SelectionCode::Cancelled, ERROR_CANCELLED}};
    for (const auto probe : {CombineOwnership(miss, denied), CombineOwnership(denied, miss),
                             CombineOwnership(invalid, denied), CombineOwnership(denied, invalid)}) {
        LUMAIDD_TEST_ASSERT(!probe.matched && probe.result.code == SelectionCode::QueryFailed &&
                            probe.result.nativeCode == ERROR_ACCESS_DENIED);
    }
    const auto unrelated = CombineOwnership(miss, miss);
    LUMAIDD_TEST_ASSERT(!unrelated.matched && unrelated.result.code == SelectionCode::Ok);
    for (const auto probe : {CombineOwnership(denied, proven), CombineOwnership(proven, miss)})
        LUMAIDD_TEST_ASSERT(probe.matched && probe.result.code == SelectionCode::Ok);
    // An interrupted traversal wins over any other probe, even a match.
    for (const auto probe : {CombineOwnership(stopped, proven), CombineOwnership(proven, stopped)})
        LUMAIDD_TEST_ASSERT(!probe.matched && probe.result.code == SelectionCode::Cancelled);
    return EXIT_SUCCESS;
}

int DisplayPredicates()
{
    LUMAIDD_TEST_ASSERT(client::Is60Hz({60'000, 1'000}) && client::Is60Hz({60, 1}));
    LUMAIDD_TEST_ASSERT(!client::Is60Hz({60'000, 1'001}) && !client::Is60Hz({0, 0}) && !client::Is60Hz({60, 0}));
    LUMAIDD_TEST_ASSERT(!client::Is60Hz({0, 1u << 30})); // 60*d would wrap in 32 bits
    DISPLAYCONFIG_SOURCE_MODE source{};
    source.width = 2420;
    source.height = 1668;
    DISPLAYCONFIG_PATH_TARGET_INFO target{};
    target.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
    target.refreshRate = {60'000, 1'000};
    DISPLAYCONFIG_VIDEO_SIGNAL_INFO signal{};
    signal.activeSize = {2420, 1668};
    signal.vSyncFreq = {60, 1};
    LUMAIDD_TEST_ASSERT(client::MatchesDisplayMode(2420, 1668, source, target, signal));
    LUMAIDD_TEST_ASSERT(!client::MatchesDisplayMode(1668, 2420, source, target, signal));
    source.width = 1668;
    source.height = 2420;
    LUMAIDD_TEST_ASSERT(!client::MatchesDisplayMode(1668, 2420, source, target, signal));
    signal.activeSize = {1668, 2420};
    LUMAIDD_TEST_ASSERT(client::MatchesDisplayMode(1668, 2420, source, target, signal));
    target.rotation = DISPLAYCONFIG_ROTATION_ROTATE90;
    LUMAIDD_TEST_ASSERT(!client::MatchesDisplayMode(1668, 2420, source, target, signal));
    target.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
    target.refreshRate = {59, 1};
    LUMAIDD_TEST_ASSERT(!client::MatchesDisplayMode(1668, 2420, source, target, signal));
    target.refreshRate = {60, 1};
    signal.vSyncFreq = {60'000, 1'001};
    LUMAIDD_TEST_ASSERT(!client::MatchesDisplayMode(1668, 2420, source, target, signal));
    return EXIT_SUCCESS;
}
} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(Mappings() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(DevmodeAssembly() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(ReadbackInterpretation() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(RotateAndConfirm() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(NothingWritten() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(FailedWrites() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(StopAroundWrite() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(EntryArguments() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(FinishConfirmation() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(OwnershipDiagnostics() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(DisplayPredicates() == EXIT_SUCCESS);
    return EXIT_SUCCESS;
}

// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#pragma once

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace lumaidd::client {

enum class SelectionCode {
    Ok, QueryFailed, AmbiguousPath, ClonedSource, ModeUnavailable, SourceChanged,
    ApplyFailed, WaitFailed, SelectionTimeout, InactiveTimeout, ConfirmationTimeout,
    Cancelled, LeaseLost
};

// ConfirmedReadback on Cancelled means a timely, complete mode match was
// already observed; it is not a successful guard check for the caller.
enum class SelectionStage { None, ActiveQuery, PreWriteQuery, ConfirmedReadback };

struct SelectionResult {
    SelectionCode code{SelectionCode::Ok};
    // Win32/CCD, signed DISP_CHANGE for ApplyFailed, or guard HRESULT for LeaseLost.
    LONG nativeCode{};
    SelectionStage stage{SelectionStage::None};
};

// Optional veto for the owner of the software device. Checked on the calling
// thread while polling, immediately before a topology write, and on confirmation.
class SelectionGuard {
public:
    virtual ~SelectionGuard() = default;
    virtual HRESULT Check() noexcept = 0;
};

bool Is60Hz(DISPLAYCONFIG_RATIONAL rate) noexcept;
bool MatchesDisplayMode(UINT width, UINT height, const DISPLAYCONFIG_SOURCE_MODE& source,
                        const DISPLAYCONFIG_PATH_TARGET_INFO& target,
                        const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& signal) noexcept;

namespace detail {
// Ok without a match is a normal miss. QueryFailed carries an actual PnP/CCD
// error. A stopped or expired traversal is neither and must not be retried.
struct OwnershipProbe {
    SelectionResult result{};
    bool matched{};
};
OwnershipProbe CombineOwnership(OwnershipProbe left, OwnershipProbe right) noexcept;

using SelectionClock = std::chrono::steady_clock;
SelectionResult FinishConfirmation(HANDLE stop, SelectionGuard* guard, SelectionClock::time_point deadline,
                                   SelectionClock::time_point (*now)() noexcept) noexcept;
} // namespace detail

// One 10 s budget covers discovery, enumeration, revalidation and confirmation.
// Polling waits are interruptible. An in-flight synchronous Win32 call (CCD, PnP,
// ChangeDisplaySettingsExW) cannot be preempted by the stop signal or deadline:
// returning to the caller may take longer.
// No console output. The caller owns the event/guard for the duration of the call.
[[nodiscard]] SelectionResult SelectDisplayMode(std::wstring_view instanceId, UINT width, UINT height,
                                                HANDLE stopEvent, SelectionGuard* guard = nullptr) noexcept;
[[nodiscard]] SelectionResult SelectDisplayMode(std::wstring_view instanceId, UINT width, UINT height,
                                                std::stop_token stop, SelectionGuard* guard = nullptr) noexcept;

// Finds the active display of the software device instance and returns its
// GDI source name (e.g. \\.\DISPLAY3), usable with EnumDisplaySettingsExW and
// ChangeDisplaySettingsExW. InactiveTimeout with ERROR_NOT_FOUND means the
// device has no active display path. Budget: 2 s for a settling topology.
[[nodiscard]] SelectionResult FindDisplay(std::wstring_view instanceId, std::wstring& gdiDeviceName,
                                          HANDLE stopEvent) noexcept;
[[nodiscard]] SelectionResult FindDisplay(std::wstring_view instanceId, std::wstring& gdiDeviceName,
                                          std::stop_token stop = {}) noexcept;

// In-place desktop rotation. Values are DEVMODE dmDisplayOrientation:
// the desktop turned clockwise from the unrotated mode. Windows draws the turned
// desktop into the unchanged mode, so the SwapChain surface and encoded size stay.
enum class DisplayRotation : DWORD {
    Identity = DMDO_DEFAULT, Rotate90 = DMDO_90, Rotate180 = DMDO_180, Rotate270 = DMDO_270
};

// Rotation degrees (0, 90, 180, 270) <-> DisplayRotation; nullopt otherwise.
[[nodiscard]] std::optional<DisplayRotation> RotationFromDegrees(std::uint32_t degrees) noexcept;
[[nodiscard]] std::uint16_t RotationDegrees(DisplayRotation rotation) noexcept;

enum class RotationCode {
    Ok,
    InvalidArgument,  // invalid instance ID, zero size, or a value outside DMDO_*
    LookupFailed,     // CCD/PnP lookup failed or its budget expired; see lookup
    NotFound,         // lookup completed without an active path owned by the instance
    ReadFailed,       // current settings unreadable before any write; nativeCode is Win32
    UnexpectedMode,   // current settings are not the mode in any orientation; nothing written
    ApplyFailed,      // ChangeDisplaySettingsExW failed; nativeCode == changeResult (DISP_CHANGE_*)
    ReadbackMismatch, // the call succeeded but the read-back is not the requested rotation;
                      // nativeCode is ERROR_INVALID_DATA, or the read's Win32 error
    Cancelled,        // stop seen before the write (restore Kept) or right after it (Skipped)
    WaitFailed,       // the stop event could not be waited on; nativeCode is Win32
    LeaseLost         // the guard vetoed the write; nativeCode is its HRESULT
};

// What happened to the rotation in effect before the call.
enum class RestoreCode {
    NotNeeded, // Ok: the requested rotation is in effect
    Kept,      // nothing was written, or the read-back after a failed write shows it unchanged
    Restored,  // written back after a failed write and confirmed by read-back
    Failed,    // restore write failed or its read-back differs: the rotation is unknown
    Skipped    // stop seen after a write and before any restore: the rotation is unknown
};

// Raw EnumDisplaySettingsExW(ENUM_CURRENT_SETTINGS) fields. width/height are the
// desktop size, i.e. the mode's size swapped for DMDO_90/DMDO_270.
struct DisplaySettings {
    DWORD width{};
    DWORD height{};
    DWORD frequency{};
    DWORD orientation{};
};

struct RotationResult {
    RotationCode code{RotationCode::Ok};
    LONG nativeCode{};
    SelectionResult lookup{}; // diagnosis for LookupFailed only
    DisplayRotation requested{DisplayRotation::Identity};
    std::optional<DisplaySettings> before; // read before deciding to write
    std::optional<DisplaySettings> after;  // read after the requested write
    // before/after as the unrotated mode in some orientation; nullopt if unread or another mode.
    std::optional<DisplayRotation> previous;
    std::optional<DisplayRotation> actual; // equals previous when nothing had to be written
    bool applied{};                        // ChangeDisplaySettingsExW was called for requested
    LONG changeResult{DISP_CHANGE_SUCCESSFUL};
    std::chrono::microseconds applyDuration{}; // that blocking call alone
    RestoreCode restore{RestoreCode::NotNeeded};
    LONG restoreResult{DISP_CHANGE_SUCCESSFUL}; // only if a restore write was made
    std::chrono::microseconds restoreDuration{};
    std::optional<DisplayRotation> restored;    // read back after the restore write
    std::chrono::microseconds totalDuration{};  // lookup, writes and read-backs
};

namespace detail {
// Only the size, rate and orientation: no DM_POSITION, so Windows re-lays out
// the turned desktop next to its neighbours instead of overlapping them.
inline constexpr DWORD kRotationFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION;
struct DesktopSize {
    UINT width{};
    UINT height{};
};
[[nodiscard]] std::optional<DisplayRotation> RotationFromDmdo(DWORD orientation) noexcept;
// DMDO_90/DMDO_270 swap the desktop size of the unrotated width x height mode.
[[nodiscard]] DesktopSize RotatedSize(UINT width, UINT height, DisplayRotation rotation) noexcept;
[[nodiscard]] DEVMODEW BuildRotationMode(UINT width, UINT height, DisplayRotation rotation) noexcept;
// The rotation if settings are exactly width x height @60 Hz turned by it.
[[nodiscard]] std::optional<DisplayRotation> SessionRotation(const DisplaySettings& settings,
                                                             UINT width, UINT height) noexcept;

// One located GDI source; the seam for the write, read-back and restore decisions.
class RotationSource {
public:
    virtual ~RotationSource() = default;
    virtual bool ReadCurrent(DisplaySettings& settings, LONG& error) noexcept = 0;
    virtual LONG Apply(const DEVMODEW& mode) noexcept = 0; // DISP_CHANGE_*
};
// Everything SetDisplayRotation does after the lookup; totalDuration is left zero.
[[nodiscard]] RotationResult RotateSource(RotationSource& source, UINT width, UINT height, DisplayRotation rotation,
                                          HANDLE stop, SelectionGuard* guard) noexcept;
} // namespace detail

// Sets dmDisplayOrientation of the active GDI source whose PnP ancestry contains
// instanceId, located as by SelectDisplayMode (never by display number), and
// isolated from clones. width x height is the unrotated mode at 60 Hz: it must be
// in effect in some orientation and remains so. Writes only if the rotation
// differs, with ChangeDisplaySettingsExW flags 0 (dynamic, not persisted).
// A 2 s budget bounds only the interruptible lookup. The blocking call cannot be
// interrupted: the stop signal is checked right before and after it, and the guard
// right before it. After a failed write, the settings are read back; if the
// previous rotation is not in effect it is written back once (stop permitting).
// No console output. The caller owns the event/guard for the duration of the call.
[[nodiscard]] RotationResult SetDisplayRotation(std::wstring_view instanceId, UINT width, UINT height,
                                                DisplayRotation rotation, HANDLE stopEvent,
                                                SelectionGuard* guard = nullptr) noexcept;
[[nodiscard]] RotationResult SetDisplayRotation(std::wstring_view instanceId, UINT width, UINT height,
                                                DisplayRotation rotation, std::stop_token stop,
                                                SelectionGuard* guard = nullptr) noexcept;

} // namespace lumaidd::client

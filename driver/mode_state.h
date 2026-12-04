// SPDX-License-Identifier: MS-PL
#pragma once

#include <atomic>
#include <cstdint>

#include "lumaidd/protocol/frame_contract.h"

namespace lumaidd::driver {

// The active size of a mode in pixels. Every mode is 60 Hz progressive
// (kRefreshHz); {} (0x0) means no mode, e.g. no active commit.
struct ModeSize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    constexpr bool IsSet() const noexcept { return width != 0 && height != 0; }
    friend constexpr bool operator==(const ModeSize&, const ModeSize&) noexcept = default;
};

// Range of a declared size: each side 1..kMaxModeDimension (the D3D11 texture
// limit). Anything outside is rejected, never scaled down. The driver imposes
// no encoder-specific constraint (even sides, alignment, macroblock budgets);
// a client that needs one validates the size before creating the device.
inline constexpr std::uint32_t kMaxModeSide = protocol::kMaxModeDimension;

constexpr bool IsSupportedModeSize(std::uint32_t width, std::uint32_t height) noexcept
{
    return protocol::IsValidModeSize(width, height);
}

constexpr bool IsSupportedModeSize(ModeSize size) noexcept
{
    return IsSupportedModeSize(size.width, size.height);
}

// A monitor has exactly one mode, its creation-time size. Returns that mode if
// width x height is exactly it (not swapped, not nearby), otherwise {}.
constexpr ModeSize MatchMode(std::uint32_t width, std::uint32_t height, ModeSize supported) noexcept
{
    return supported.IsSet() && supported.width == width && supported.height == height ? supported : ModeSize{};
}

// A ModeSize in one lock-free 64-bit word (width high, height low), so both
// sides are always read and written together.
class AtomicModeSize {
public:
    void Store(ModeSize mode) noexcept
    {
        m_packed.store((static_cast<std::uint64_t>(mode.width) << 32) | mode.height);
    }

    ModeSize Load() const noexcept
    {
        const std::uint64_t packed = m_packed.load();
        return {static_cast<std::uint32_t>(packed >> 32), static_cast<std::uint32_t>(packed)};
    }

private:
    std::atomic<std::uint64_t> m_packed{0};
};

// Monitor-wide state. Only CommitModes writes it, after validating the signal;
// {} means no active mode was committed. A worker can read it without
// taking the processor mutex while a callback is joining that worker.
class ModeState {
public:
    bool TryCommitActive(ModeSize mode, bool progressive, std::uint32_t vSyncNumerator,
                         std::uint32_t vSyncDenominator, std::uint32_t vSyncDivider,
                         std::uint32_t refreshHz) noexcept
    {
        if (!mode.IsSet() || !progressive || vSyncDivider != 1 || vSyncDenominator == 0 ||
            vSyncNumerator != static_cast<std::uint64_t>(refreshHz) * vSyncDenominator) {
            return false;
        }
        Commit(mode);
        return true;
    }

    void Commit(ModeSize mode) noexcept { m_committed.Store(mode); }
    ModeSize Committed() const noexcept { return m_committed.Load(); }

private:
    AtomicModeSize m_committed;
};

// One instance per worker/chain. IddCx.h (1.4), ASSIGN_SWAPCHAIN: the surfaces
// have the target mode's resolution. Check the first one against the latest
// active commit, if any; without one, a supported surface can fix the chain
// size without setting the monitor's mode. Later commits never change this latch.
class SwapChainMode {
public:
    bool ConfirmSurface(ModeSize actual, const ModeState& modes) noexcept
    {
        if (m_locked.IsSet()) {
            return actual == m_locked;
        }
        if (!actual.IsSet()) {
            return false;
        }
        // Read at first surface, not at Assign: a commit can arrive in between.
        const ModeSize expected = modes.Committed();
        if (expected.IsSet() && expected != actual) {
            // Don't publish a conflicting frame. The replacement can use a
            // subsequent commit; no chain can reject or overwrite that commit.
            return false;
        }
        m_locked = actual;
        return true;
    }

private:
    ModeSize m_locked{};
};

} // namespace lumaidd::driver

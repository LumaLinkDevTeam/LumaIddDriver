// SPDX-License-Identifier: MS-PL
// driver/mode_state.h: active-mode commits, swap-chain latching and the mode size range.
#include "mode_state.h"
#include "test_assert.h"

#include <cstdint>
#include <initializer_list>

namespace {

using lumaidd::driver::AtomicModeSize;
using lumaidd::driver::kMaxModeSide;
using lumaidd::driver::IsSupportedModeSize;
using lumaidd::driver::MatchMode;
using lumaidd::driver::ModeSize;
using lumaidd::driver::ModeState;
using lumaidd::driver::SwapChainMode;

// Two distinct sizes for the monitor-wide latch tests; a real monitor offers one.
constexpr ModeSize kLandscape{2420, 1668};
constexpr ModeSize kPortrait{1668, 2420};
constexpr ModeSize kPhone{2556, 1178};
constexpr ModeSize kNone{};

int TestActiveCommitAcceptsDividerOne()
{
    ModeState modes;
    LUMAIDD_TEST_ASSERT(modes.TryCommitActive(kLandscape, true, 60, 1, 1, 60));
    LUMAIDD_TEST_ASSERT(modes.Committed() == kLandscape);
    LUMAIDD_TEST_ASSERT(modes.TryCommitActive(kPhone, true, 60, 1, 1, 60));
    LUMAIDD_TEST_ASSERT(modes.Committed() == kPhone);
    return EXIT_SUCCESS;
}

int TestActiveCommitRejectsDividerTwo()
{
    ModeState modes;
    LUMAIDD_TEST_ASSERT(modes.TryCommitActive(kLandscape, true, 60, 1, 1, 60));
    // A matching size, but 60/1 divided by 2 is 30 Hz.
    LUMAIDD_TEST_ASSERT(!modes.TryCommitActive(kPortrait, true, 60, 1, 2, 60));
    LUMAIDD_TEST_ASSERT(modes.Committed() == kLandscape);
    return EXIT_SUCCESS;
}

int TestActiveCommitRejectsDividerZero()
{
    ModeState modes;
    LUMAIDD_TEST_ASSERT(!modes.TryCommitActive(kPortrait, true, 60, 1, 0, 60));
    LUMAIDD_TEST_ASSERT(modes.Committed() == kNone);
    return EXIT_SUCCESS;
}

int TestActiveCommitRejectsNoMode()
{
    ModeState modes;
    // MatchMode yields {} for any size other than the monitor's own.
    LUMAIDD_TEST_ASSERT(!modes.TryCommitActive(kNone, true, 60, 1, 1, 60));
    LUMAIDD_TEST_ASSERT(!modes.TryCommitActive(ModeSize{2420, 0}, true, 60, 1, 1, 60));
    LUMAIDD_TEST_ASSERT(!modes.Committed().IsSet());
    LUMAIDD_TEST_ASSERT(!modes.TryCommitActive(kLandscape, false, 60, 1, 1, 60));
    LUMAIDD_TEST_ASSERT(!modes.TryCommitActive(kLandscape, true, 30, 1, 1, 60));
    LUMAIDD_TEST_ASSERT(modes.Committed() == kNone);
    return EXIT_SUCCESS;
}

int TestCommitWhileOldChainLives()
{
    ModeState modes;
    modes.Commit(kLandscape);
    SwapChainMode oldChain;
    LUMAIDD_TEST_ASSERT(oldChain.ConfirmSurface(kLandscape, modes));

    modes.Commit(kPortrait);
    LUMAIDD_TEST_ASSERT(modes.Committed() == kPortrait);
    LUMAIDD_TEST_ASSERT(oldChain.ConfirmSurface(kLandscape, modes));
    LUMAIDD_TEST_ASSERT(!oldChain.ConfirmSurface(kPortrait, modes));

    SwapChainMode replacement;
    LUMAIDD_TEST_ASSERT(replacement.ConfirmSurface(kPortrait, modes));
    LUMAIDD_TEST_ASSERT(!replacement.ConfirmSurface(kLandscape, modes));
    return EXIT_SUCCESS;
}

int TestCommitBetweenAssignmentAndFirstSurface()
{
    ModeState modes;
    modes.Commit(kLandscape);
    SwapChainMode newChain;
    modes.Commit(kPortrait);
    LUMAIDD_TEST_ASSERT(newChain.ConfirmSurface(kPortrait, modes));

    SwapChainMode wrongSize;
    LUMAIDD_TEST_ASSERT(!wrongSize.ConfirmSurface(kLandscape, modes));
    return EXIT_SUCCESS;
}

int TestSurfaceBeforeFirstCommit()
{
    ModeState modes;
    SwapChainMode unknownSize;
    LUMAIDD_TEST_ASSERT(!unknownSize.ConfirmSurface(kNone, modes));

    SwapChainMode newChain;
    LUMAIDD_TEST_ASSERT(newChain.ConfirmSurface(kPortrait, modes));
    LUMAIDD_TEST_ASSERT(modes.Committed() == kNone);
    modes.Commit(kPortrait);
    LUMAIDD_TEST_ASSERT(newChain.ConfirmSurface(kPortrait, modes));
    return EXIT_SUCCESS;
}

int TestSurfaceBeforeChangedCommit()
{
    ModeState modes;
    modes.Commit(kLandscape);
    {
        // The only known commit is still kLandscape. The driver abandons
        // a conflicting chain rather than publishing an unconfirmed mode.
        SwapChainMode earlyChain;
        LUMAIDD_TEST_ASSERT(!earlyChain.ConfirmSurface(kPortrait, modes));
    }

    modes.Commit(kPortrait);
    SwapChainMode replacement;
    LUMAIDD_TEST_ASSERT(replacement.ConfirmSurface(kPortrait, modes));
    return EXIT_SUCCESS;
}

int TestInactiveCommitDoesNotUnlockChain()
{
    ModeState modes;
    modes.Commit(kLandscape);
    SwapChainMode oldChain;
    LUMAIDD_TEST_ASSERT(oldChain.ConfirmSurface(kLandscape, modes));
    modes.Commit(kNone);
    LUMAIDD_TEST_ASSERT(oldChain.ConfirmSurface(kLandscape, modes));
    LUMAIDD_TEST_ASSERT(!oldChain.ConfirmSurface(kPortrait, modes));

    SwapChainMode replacement;
    LUMAIDD_TEST_ASSERT(replacement.ConfirmSurface(kPortrait, modes));
    return EXIT_SUCCESS;
}

int TestSurfaceOutsideDeviceMode()
{
    // As in the driver's first-frame check: the surface size is mapped
    // through the device's only mode before the chain latch sees it.
    ModeState modes;
    LUMAIDD_TEST_ASSERT(modes.TryCommitActive(MatchMode(2556, 1178, kPhone), true, 60, 1, 1, 60));
    SwapChainMode swapped;
    LUMAIDD_TEST_ASSERT(!swapped.ConfirmSurface(MatchMode(1178, 2556, kPhone), modes));
    SwapChainMode chain;
    LUMAIDD_TEST_ASSERT(chain.ConfirmSurface(MatchMode(2556, 1178, kPhone), modes));
    LUMAIDD_TEST_ASSERT(!chain.ConfirmSurface(MatchMode(2420, 1668, kPhone), modes));
    return EXIT_SUCCESS;
}

// The driver limits each side to 1..16384 (the D3D11 texture limit) and adds no
// encoder constraint: odd sides and extreme aspect ratios are accepted.
int TestModeSideBoundary()
{
    static_assert(kMaxModeSide == 16384);
    static_assert(kMaxModeSide == lumaidd::protocol::kMaxModeDimension);
    static_assert(IsSupportedModeSize(1, 1));
    static_assert(!IsSupportedModeSize(0, 1));

    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(0, 0));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(0, 1080));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(1920, 0));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(kNone));
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(1, 1));
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(1, 1080));
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(1920, 1));
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(16384, 16384));
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(16384, 1));
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(1, 16384));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(16385, 1080));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(1920, 16385));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(16385, 16385));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(16385, 16384));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(16384, 16385));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(UINT32_MAX, UINT32_MAX));
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(ModeSize{16384, 16384}));
    LUMAIDD_TEST_ASSERT(!IsSupportedModeSize(ModeSize{16385, 1}));
    // Sizes an encoder might refuse are still the driver's business only by range.
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(2556, 1179));
    LUMAIDD_TEST_ASSERT(IsSupportedModeSize(16384, 2178));
    // Same answer as the wire contract, which the client validates against.
    for (const std::uint32_t side : {0u, 1u, 16384u, 16385u}) {
        LUMAIDD_TEST_ASSERT(IsSupportedModeSize(side, 1080) == lumaidd::protocol::IsValidModeSize(side, 1080));
        LUMAIDD_TEST_ASSERT(IsSupportedModeSize(1920, side) == lumaidd::protocol::IsValidModeSize(1920, side));
    }
    return EXIT_SUCCESS;
}

int TestAtomicModeSizeRoundTrip()
{
    AtomicModeSize stored;
    LUMAIDD_TEST_ASSERT(stored.Load() == kNone);
    stored.Store(kPhone);
    LUMAIDD_TEST_ASSERT(stored.Load() == kPhone);
    // Width and height never bleed into each other.
    stored.Store(ModeSize{UINT32_MAX, 1});
    LUMAIDD_TEST_ASSERT(stored.Load() == (ModeSize{UINT32_MAX, 1}));
    stored.Store(ModeSize{1, UINT32_MAX});
    LUMAIDD_TEST_ASSERT(stored.Load() == (ModeSize{1, UINT32_MAX}));
    stored.Store(kNone);
    LUMAIDD_TEST_ASSERT(!stored.Load().IsSet());
    return EXIT_SUCCESS;
}

} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(TestActiveCommitAcceptsDividerOne() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestActiveCommitRejectsDividerTwo() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestActiveCommitRejectsDividerZero() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestActiveCommitRejectsNoMode() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestCommitWhileOldChainLives() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestCommitBetweenAssignmentAndFirstSurface() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestSurfaceBeforeFirstCommit() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestSurfaceBeforeChangedCommit() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestInactiveCommitDoesNotUnlockChain() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestSurfaceOutsideDeviceMode() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestAtomicModeSizeRoundTrip() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestModeSideBoundary() == EXIT_SUCCESS);
    return EXIT_SUCCESS;
}

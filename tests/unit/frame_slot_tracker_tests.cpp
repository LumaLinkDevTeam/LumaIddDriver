// SPDX-License-Identifier: MS-PL
// driver/frame_slot_tracker.h: slot states, generations and keyed-mutex keys. No WDK.
#include "frame_slot_tracker.h"
#include "test_assert.h"

#include <cstdint>

namespace {

using lumaidd::driver::FrameReservation;
using lumaidd::driver::FrameSlotSnapshot;
using lumaidd::driver::FrameSlotState;
using lumaidd::driver::FrameSlotTracker;
using lumaidd::driver::ReserveFrameResult;
using lumaidd::protocol::FrameCompletion;
using lumaidd::protocol::FramePublication;

static_assert(FrameSlotTracker::kCapacity ==
              lumaidd::protocol::kSharedTextureSlotCount);
static_assert(lumaidd::protocol::kFramePublicationQueueCapacity == 1);

FramePublication Publication(const FrameReservation& reservation, std::uint64_t frame,
                             std::uint64_t acquireKey, std::uint64_t releaseKey)
{
    return FramePublication{reservation.generation, frame, reservation.slotIndex,
                            acquireKey, releaseKey};
}

FrameCompletion Completion(const FramePublication& publication)
{
    return FrameCompletion{publication.generation, publication.frameNumber,
                           publication.slotIndex};
}

FrameSlotSnapshot Snapshot(const FrameSlotTracker& tracker, std::uint32_t slot)
{
    FrameSlotSnapshot snapshot;
    if (!tracker.TryGetSlot(slot, snapshot)) {
        std::abort();
    }
    return snapshot;
}

int TestReservationAndAbort()
{
    FrameSlotTracker tracker;
    FrameReservation reservation;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(reservation) == ReserveFrameResult::Inactive);
    LUMAIDD_TEST_ASSERT(!tracker.BeginGeneration(0));
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(7));

    FrameReservation reservations[FrameSlotTracker::kCapacity];
    for (std::uint32_t i = 0; i < FrameSlotTracker::kCapacity; ++i) {
        LUMAIDD_TEST_ASSERT(tracker.TryReserve(reservations[i]) == ReserveFrameResult::Reserved);
        LUMAIDD_TEST_ASSERT(reservations[i].slotIndex == i);
        LUMAIDD_TEST_ASSERT(reservations[i].generation == 7);
        LUMAIDD_TEST_ASSERT(reservations[i].producerKey == 0);
    }
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(reservation) == ReserveFrameResult::NoFreeSlot);
    tracker.Abort(reservations[1]);
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, 1).state == FrameSlotState::Free);
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(reservation) == ReserveFrameResult::Reserved);
    LUMAIDD_TEST_ASSERT(reservation.slotIndex == 1);
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, 1).state == FrameSlotState::Writing);

    tracker.Invalidate();
    LUMAIDD_TEST_ASSERT(!tracker.Active());
    LUMAIDD_TEST_ASSERT(tracker.PendingSlot() == FrameSlotTracker::kNoSlot);
    for (std::uint32_t i = 0; i < FrameSlotTracker::kCapacity; ++i) {
        LUMAIDD_TEST_ASSERT(Snapshot(tracker, i).state == FrameSlotState::Free);
    }
    return EXIT_SUCCESS;
}

int TestCompletionValidation()
{
    FrameSlotTracker tracker;
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(9));
    FrameReservation reservation;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(reservation) == ReserveFrameResult::Reserved);
    const auto published = Publication(reservation, 42, 11, 12);
    LUMAIDD_TEST_ASSERT(tracker.Publish(reservation, published));
    LUMAIDD_TEST_ASSERT(tracker.PendingSlot() == 0);
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, 0).state == FrameSlotState::Published);

    FramePublication taken;
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(9, taken));
    LUMAIDD_TEST_ASSERT(taken.generation == published.generation);
    LUMAIDD_TEST_ASSERT(taken.frameNumber == published.frameNumber);
    LUMAIDD_TEST_ASSERT(taken.slotIndex == published.slotIndex);
    LUMAIDD_TEST_ASSERT(taken.acquireKey == 11 && taken.releaseKey == 12);
    LUMAIDD_TEST_ASSERT(tracker.PendingSlot() == FrameSlotTracker::kNoSlot);
    auto slot = Snapshot(tracker, 0);
    LUMAIDD_TEST_ASSERT(slot.state == FrameSlotState::ClientHeld);
    LUMAIDD_TEST_ASSERT(slot.producerKey == 12);

    LUMAIDD_TEST_ASSERT(!tracker.Complete(FrameCompletion{8, 42, 0}));
    LUMAIDD_TEST_ASSERT(!tracker.Complete(FrameCompletion{9, 41, 0}));
    LUMAIDD_TEST_ASSERT(!tracker.Complete(FrameCompletion{9, 42, 1}));
    LUMAIDD_TEST_ASSERT(!tracker.Complete(FrameCompletion{9, 42, FrameSlotTracker::kCapacity}));
    LUMAIDD_TEST_ASSERT(!tracker.Complete(FrameCompletion{0, 42, 0}));
    LUMAIDD_TEST_ASSERT(!tracker.Complete(FrameCompletion{9, 0, 0}));
    LUMAIDD_TEST_ASSERT(!tracker.InvalidateGeneration(0));
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, 0).state == FrameSlotState::ClientHeld);
    LUMAIDD_TEST_ASSERT(tracker.Complete(Completion(taken)));
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, 0).state == FrameSlotState::Free);
    LUMAIDD_TEST_ASSERT(!tracker.Complete(Completion(taken)));

    LUMAIDD_TEST_ASSERT(tracker.TryReserve(reservation) == ReserveFrameResult::Reserved);
    LUMAIDD_TEST_ASSERT(reservation.producerKey == 12);
    return EXIT_SUCCESS;
}

int TestLatestPublicationWins()
{
    FrameSlotTracker tracker;
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(10));
    FrameReservation first;
    FrameReservation second;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(first) == ReserveFrameResult::Reserved);
    const auto old = Publication(first, 1, 101, 102);
    LUMAIDD_TEST_ASSERT(tracker.Publish(first, old));
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(second) == ReserveFrameResult::Reserved);
    const auto newest = Publication(second, 2, 201, 202);
    LUMAIDD_TEST_ASSERT(tracker.Publish(second, newest));

    LUMAIDD_TEST_ASSERT(tracker.PendingSlot() == second.slotIndex);
    const auto obsolete = Snapshot(tracker, first.slotIndex);
    LUMAIDD_TEST_ASSERT(obsolete.state == FrameSlotState::Free);
    // An unpublished frame was released to acquireKey, never to releaseKey.
    LUMAIDD_TEST_ASSERT(obsolete.producerKey == 101);
    LUMAIDD_TEST_ASSERT(!tracker.Complete(Completion(old)));

    FramePublication taken;
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(10, taken));
    LUMAIDD_TEST_ASSERT(taken.frameNumber == 2 && taken.slotIndex == second.slotIndex);
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, second.slotIndex).producerKey == 202);
    LUMAIDD_TEST_ASSERT(!tracker.Complete(Completion(old)));
    LUMAIDD_TEST_ASSERT(tracker.Complete(Completion(newest)));
    return EXIT_SUCCESS;
}

int TestHeldSlotsApplyBackpressure()
{
    FrameSlotTracker tracker;
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(20));
    FramePublication held[FrameSlotTracker::kCapacity];
    for (std::uint32_t i = 0; i < FrameSlotTracker::kCapacity; ++i) {
        FrameReservation reservation;
        LUMAIDD_TEST_ASSERT(tracker.TryReserve(reservation) == ReserveFrameResult::Reserved);
        const auto published = Publication(reservation, i + 1, 10 + i * 2, 11 + i * 2);
        LUMAIDD_TEST_ASSERT(tracker.Publish(reservation, published));
        LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(20, held[i]));
    }
    FrameReservation extra;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(extra) == ReserveFrameResult::NoFreeSlot);
    FramePublication none;
    LUMAIDD_TEST_ASSERT(!tracker.TryTakePublished(20, none));
    for (const auto& publication : held) {
        LUMAIDD_TEST_ASSERT(tracker.Complete(Completion(publication)));
    }
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(extra) == ReserveFrameResult::Reserved);
    return EXIT_SUCCESS;
}

int TestDisconnectAndStaleGeneration()
{
    FrameSlotTracker tracker;
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(30));
    FrameReservation oldReservation;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(oldReservation) == ReserveFrameResult::Reserved);
    const auto old = Publication(oldReservation, 77, 301, 302);
    LUMAIDD_TEST_ASSERT(tracker.Publish(oldReservation, old));
    FramePublication oldTaken;
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(30, oldTaken));
    LUMAIDD_TEST_ASSERT(!tracker.InvalidateGeneration(31));
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, 0).state == FrameSlotState::ClientHeld);
    LUMAIDD_TEST_ASSERT(tracker.InvalidateGeneration(30));
    LUMAIDD_TEST_ASSERT(!tracker.Complete(Completion(oldTaken)));

    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(31));
    FrameReservation reservations[FrameSlotTracker::kCapacity];
    for (auto& reservation : reservations) {
        LUMAIDD_TEST_ASSERT(tracker.TryReserve(reservation) == ReserveFrameResult::Reserved);
    }
    tracker.Abort(reservations[1]);
    tracker.Abort(reservations[2]);
    const auto current = Publication(reservations[0], 77, 401, 402);
    LUMAIDD_TEST_ASSERT(tracker.Publish(reservations[0], current));
    FramePublication currentTaken;
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(31, currentTaken));
    // Same slot and frame number as the old generation still cannot complete it.
    LUMAIDD_TEST_ASSERT(!tracker.Complete(Completion(oldTaken)));
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, 0).state == FrameSlotState::ClientHeld);
    LUMAIDD_TEST_ASSERT(tracker.Complete(Completion(currentTaken)));
    return EXIT_SUCCESS;
}

int TestStaleTakeDoesNotConsumeCurrentGeneration()
{
    FrameSlotTracker tracker;
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(50));
    FrameReservation oldReservation;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(oldReservation) == ReserveFrameResult::Reserved);
    const auto old = Publication(oldReservation, 88, 501, 502);
    LUMAIDD_TEST_ASSERT(tracker.Publish(oldReservation, old));
    LUMAIDD_TEST_ASSERT(tracker.InvalidateGeneration(50));

    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(51));
    FrameReservation currentReservation;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(currentReservation) == ReserveFrameResult::Reserved);
    const auto current = Publication(currentReservation, 88, 601, 602);
    LUMAIDD_TEST_ASSERT(tracker.Publish(currentReservation, current));
    LUMAIDD_TEST_ASSERT(current.slotIndex == old.slotIndex);
    const auto before = Snapshot(tracker, current.slotIndex);

    FramePublication rejected;
    LUMAIDD_TEST_ASSERT(!tracker.TryTakePublished(50, rejected));
    LUMAIDD_TEST_ASSERT(rejected.generation == 0);
    LUMAIDD_TEST_ASSERT(!tracker.TryTakePublished(52, rejected));
    LUMAIDD_TEST_ASSERT(!tracker.TryTakePublished(0, rejected));
    LUMAIDD_TEST_ASSERT(tracker.PendingSlot() == current.slotIndex);
    const auto after = Snapshot(tracker, current.slotIndex);
    LUMAIDD_TEST_ASSERT(after.state == before.state);
    LUMAIDD_TEST_ASSERT(after.generation == before.generation);
    LUMAIDD_TEST_ASSERT(after.frameNumber == before.frameNumber);
    LUMAIDD_TEST_ASSERT(after.producerKey == before.producerKey);
    LUMAIDD_TEST_ASSERT(after.acquireKey == before.acquireKey);
    LUMAIDD_TEST_ASSERT(after.releaseKey == before.releaseKey);

    FramePublication taken;
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(51, taken));
    LUMAIDD_TEST_ASSERT(taken.generation == current.generation);
    LUMAIDD_TEST_ASSERT(taken.frameNumber == current.frameNumber);
    LUMAIDD_TEST_ASSERT(taken.slotIndex == current.slotIndex);
    LUMAIDD_TEST_ASSERT(taken.acquireKey == 601 && taken.releaseKey == 602);
    LUMAIDD_TEST_ASSERT(tracker.Complete(Completion(taken)));
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, current.slotIndex).state == FrameSlotState::Free);
    return EXIT_SUCCESS;
}

int TestStaleReservationCannotPublish()
{
    FrameSlotTracker tracker;
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(40));
    FrameReservation stale;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(stale) == ReserveFrameResult::Reserved);
    const auto publication = Publication(stale, 1, 501, 502);
    LUMAIDD_TEST_ASSERT(tracker.InvalidateGeneration(40));
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(41));
    LUMAIDD_TEST_ASSERT(!tracker.Publish(stale, publication));
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, stale.slotIndex).state == FrameSlotState::Free);
    return EXIT_SUCCESS;
}

// The driver's disconnect rebuild publishes its cached last frame as frame 1
// of the new generation through the ordinary reserve/publish path. A fresh
// surface arriving next either supersedes it (not yet taken) or uses another
// slot (taken); the old generation's held frame can never complete either.
int TestRebuiltGenerationCachedFirstFrame()
{
    FrameSlotTracker tracker;
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(60));
    FrameReservation oldReservation;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(oldReservation) == ReserveFrameResult::Reserved);
    const auto old = Publication(oldReservation, 9, 701, 702);
    LUMAIDD_TEST_ASSERT(tracker.Publish(oldReservation, old));
    FramePublication oldTaken;
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(60, oldTaken));
    LUMAIDD_TEST_ASSERT(tracker.InvalidateGeneration(60));

    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(61));
    FrameReservation cached;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(cached) == ReserveFrameResult::Reserved);
    LUMAIDD_TEST_ASSERT(cached.generation == 61 && cached.slotIndex == 0);
    LUMAIDD_TEST_ASSERT(cached.producerKey == 0); // A new texture's keyed mutex starts at key 0.
    const auto first = Publication(cached, 1, 703, 704);
    LUMAIDD_TEST_ASSERT(tracker.Publish(cached, first));
    FrameReservation fresh;
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(fresh) == ReserveFrameResult::Reserved);
    LUMAIDD_TEST_ASSERT(fresh.slotIndex != cached.slotIndex && fresh.producerKey == 0);
    const auto second = Publication(fresh, 2, 705, 706);
    LUMAIDD_TEST_ASSERT(tracker.Publish(fresh, second));
    LUMAIDD_TEST_ASSERT(tracker.PendingSlot() == fresh.slotIndex);
    const auto retired = Snapshot(tracker, cached.slotIndex);
    LUMAIDD_TEST_ASSERT(retired.state == FrameSlotState::Free);
    LUMAIDD_TEST_ASSERT(retired.producerKey == first.acquireKey);
    LUMAIDD_TEST_ASSERT(!tracker.Complete(Completion(oldTaken)));
    FramePublication taken;
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(61, taken));
    LUMAIDD_TEST_ASSERT(taken.frameNumber == 2 && taken.slotIndex == fresh.slotIndex);
    LUMAIDD_TEST_ASSERT(tracker.Complete(Completion(taken)));

    LUMAIDD_TEST_ASSERT(tracker.InvalidateGeneration(61));
    LUMAIDD_TEST_ASSERT(tracker.BeginGeneration(62));
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(cached) == ReserveFrameResult::Reserved);
    LUMAIDD_TEST_ASSERT(cached.slotIndex == 0 && cached.producerKey == 0);
    const auto cachedAgain = Publication(cached, 1, 707, 708);
    LUMAIDD_TEST_ASSERT(tracker.Publish(cached, cachedAgain));
    FramePublication heldFirst;
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(62, heldFirst));
    LUMAIDD_TEST_ASSERT(heldFirst.generation == 62 && heldFirst.frameNumber == 1);
    LUMAIDD_TEST_ASSERT(tracker.TryReserve(fresh) == ReserveFrameResult::Reserved);
    LUMAIDD_TEST_ASSERT(fresh.slotIndex != heldFirst.slotIndex);
    const auto next = Publication(fresh, 2, 709, 710);
    LUMAIDD_TEST_ASSERT(tracker.Publish(fresh, next));
    LUMAIDD_TEST_ASSERT(Snapshot(tracker, heldFirst.slotIndex).state == FrameSlotState::ClientHeld);
    LUMAIDD_TEST_ASSERT(tracker.Complete(Completion(heldFirst)));
    LUMAIDD_TEST_ASSERT(tracker.TryTakePublished(62, taken));
    LUMAIDD_TEST_ASSERT(taken.frameNumber == 2 && taken.slotIndex == fresh.slotIndex);
    LUMAIDD_TEST_ASSERT(tracker.Complete(Completion(taken)));
    return EXIT_SUCCESS;
}

} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(TestReservationAndAbort() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestCompletionValidation() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestLatestPublicationWins() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestHeldSlotsApplyBackpressure() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestDisconnectAndStaleGeneration() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestStaleTakeDoesNotConsumeCurrentGeneration() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestStaleReservationCannotPublish() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestRebuiltGenerationCachedFirstFrame() == EXIT_SUCCESS);
    return EXIT_SUCCESS;
}

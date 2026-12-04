// SPDX-License-Identifier: MS-PL
#pragma once

#include "lumaidd/protocol/frame_contract.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace lumaidd::driver {

using lumaidd::protocol::FrameCompletion;
using lumaidd::protocol::FramePublication;

enum class FrameSlotState {
    Free,
    Writing, // Reserved by the SwapChain thread, but not yet published.
    Published,
    ClientHeld,
};

struct FrameReservation {
    std::uint64_t generation = 0;
    std::uint32_t slotIndex = 0;
    // Key with which the producer must acquire the mutex before overwriting.
    std::uint64_t producerKey = 0;
};

struct FrameSlotSnapshot {
    FrameSlotState state = FrameSlotState::Free;
    std::uint64_t generation = 0;
    std::uint64_t frameNumber = 0;
    std::uint64_t producerKey = 0;
    std::uint64_t acquireKey = 0;
    std::uint64_t releaseKey = 0;
};

enum class ReserveFrameResult {
    Reserved,
    NoFreeSlot,
    Inactive,
};

// Thread-free of D3D/WDK types, but internally thread-safe. The single pending
// slot is the bounded latest-frame-wins publication queue. GPU operations are
// deliberately performed by SharedTextureSlots outside this object's locks.
class FrameSlotTracker {
public:
    static constexpr std::size_t kCapacity =
        lumaidd::protocol::kSharedTextureSlotCount;
    static constexpr std::uint32_t kNoSlot = static_cast<std::uint32_t>(kCapacity);

    bool BeginGeneration(std::uint64_t generation) noexcept
    {
        if (generation == 0) {
            return false;
        }
        std::lock_guard lock(m_mutex);
        m_generation = generation;
        m_pendingSlot = kNoSlot;
        m_active = true;
        for (std::size_t i = 0; i < kCapacity; ++i) {
            m_slots[i] = Slot{};
            m_slots[i].generation = generation;
        }
        return true;
    }

    void Invalidate() noexcept
    {
        std::lock_guard lock(m_mutex);
        InvalidateLocked();
    }

    bool InvalidateGeneration(std::uint64_t expectedGeneration) noexcept
    {
        std::lock_guard lock(m_mutex);
        if (expectedGeneration == 0 || expectedGeneration != m_generation) {
            return false;
        }
        InvalidateLocked();
        return true;
    }

    ReserveFrameResult TryReserve(FrameReservation& reservation) noexcept
    {
        reservation = {};
        std::lock_guard lock(m_mutex);
        if (!m_active) {
            return ReserveFrameResult::Inactive;
        }
        for (std::size_t i = 0; i < kCapacity; ++i) {
            Slot& slot = m_slots[i];
            if (slot.state != FrameSlotState::Free) {
                continue;
            }
            slot.state = FrameSlotState::Writing;
            reservation.generation = m_generation;
            reservation.slotIndex = static_cast<std::uint32_t>(i);
            reservation.producerKey = slot.producerKey;
            return ReserveFrameResult::Reserved;
        }
        return ReserveFrameResult::NoFreeSlot;
    }

    bool Publish(const FrameReservation& reservation,
                 const FramePublication& publication) noexcept
    {
        std::lock_guard lock(m_mutex);
        if (!m_active || reservation.generation != m_generation ||
            publication.generation != m_generation ||
            reservation.slotIndex != publication.slotIndex ||
            publication.slotIndex >= kCapacity || publication.frameNumber == 0 ||
            publication.acquireKey == 0 || publication.releaseKey == 0 ||
            publication.acquireKey == publication.releaseKey) {
            return false;
        }
        Slot& slot = m_slots[publication.slotIndex];
        if (slot.state != FrameSlotState::Writing || slot.generation != m_generation) {
            return false;
        }
        if (m_pendingSlot != kNoSlot) {
            if (m_pendingSlot >= kCapacity) {
                return false;
            }
            Slot& obsolete = m_slots[m_pendingSlot];
            if (obsolete.state != FrameSlotState::Published) {
                return false;
            }
            // No consumer acquired this mutex. Its current available key is
            // therefore acquireKey, not the future client releaseKey.
            obsolete.state = FrameSlotState::Free;
        }

        slot.frameNumber = publication.frameNumber;
        slot.acquireKey = publication.acquireKey;
        slot.releaseKey = publication.releaseKey;
        slot.producerKey = publication.acquireKey;
        slot.state = FrameSlotState::Published;
        m_pendingSlot = publication.slotIndex;
        return true;
    }

    void Abort(const FrameReservation& reservation) noexcept
    {
        std::lock_guard lock(m_mutex);
        if (reservation.slotIndex >= kCapacity || reservation.generation != m_generation) {
            return;
        }
        Slot& slot = m_slots[reservation.slotIndex];
        if (slot.state == FrameSlotState::Writing) {
            slot.state = FrameSlotState::Free;
        }
    }

    bool TryTakePublished(std::uint64_t expectedGeneration,
                          FramePublication& publication) noexcept
    {
        publication = {};
        std::lock_guard lock(m_mutex);
        if (!m_active || expectedGeneration == 0 || expectedGeneration != m_generation ||
            m_pendingSlot == kNoSlot || m_pendingSlot >= kCapacity) {
            return false;
        }
        Slot& slot = m_slots[m_pendingSlot];
        if (slot.state != FrameSlotState::Published) {
            return false;
        }
        publication.generation = m_generation;
        publication.frameNumber = slot.frameNumber;
        publication.slotIndex = m_pendingSlot;
        publication.acquireKey = slot.acquireKey;
        publication.releaseKey = slot.releaseKey;
        slot.state = FrameSlotState::ClientHeld;
        // Once taken, only the client's releaseKey makes the texture writable.
        slot.producerKey = slot.releaseKey;
        m_pendingSlot = kNoSlot;
        return true;
    }

    bool Complete(const FrameCompletion& completion) noexcept
    {
        std::lock_guard lock(m_mutex);
        if (!m_active || completion.generation == 0 ||
            completion.generation != m_generation ||
            completion.slotIndex >= kCapacity || completion.frameNumber == 0) {
            return false;
        }
        Slot& slot = m_slots[completion.slotIndex];
        if (slot.state != FrameSlotState::ClientHeld ||
            slot.generation != completion.generation ||
            slot.frameNumber != completion.frameNumber) {
            return false;
        }
        slot.state = FrameSlotState::Free;
        return true;
    }

    bool Active() const noexcept
    {
        std::lock_guard lock(m_mutex);
        return m_active;
    }

    std::uint64_t Generation() const noexcept
    {
        std::lock_guard lock(m_mutex);
        return m_generation;
    }

    std::uint32_t PendingSlot() const noexcept
    {
        std::lock_guard lock(m_mutex);
        return m_pendingSlot;
    }

    bool TryGetSlot(std::uint32_t slotIndex, FrameSlotSnapshot& snapshot) const noexcept
    {
        snapshot = {};
        std::lock_guard lock(m_mutex);
        if (slotIndex >= kCapacity) {
            return false;
        }
        const Slot& slot = m_slots[slotIndex];
        snapshot.state = slot.state;
        snapshot.generation = slot.generation;
        snapshot.frameNumber = slot.frameNumber;
        snapshot.producerKey = slot.producerKey;
        snapshot.acquireKey = slot.acquireKey;
        snapshot.releaseKey = slot.releaseKey;
        return true;
    }

private:
    struct Slot {
        FrameSlotState state = FrameSlotState::Free;
        std::uint64_t generation = 0;
        std::uint64_t frameNumber = 0;
        // Free/Published/ClientHeld transitions update this according to the
        // mutex's actual available key; see Publish and TryTakePublished.
        std::uint64_t producerKey = 0;
        std::uint64_t acquireKey = 0;
        std::uint64_t releaseKey = 0;
    };

    void InvalidateLocked() noexcept
    {
        m_active = false;
        m_pendingSlot = kNoSlot;
        for (auto& slot : m_slots) {
            slot.state = FrameSlotState::Free;
        }
    }

    mutable std::mutex m_mutex;
    std::array<Slot, kCapacity> m_slots{};
    std::uint64_t m_generation = 0;
    std::uint32_t m_pendingSlot = kNoSlot;
    bool m_active = false;
};

} // namespace lumaidd::driver

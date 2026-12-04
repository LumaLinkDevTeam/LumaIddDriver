// SPDX-License-Identifier: MS-PL
#pragma once

// The driver's Event Log records, between any number of producers
// (IddCx/WDF callbacks, SwapChain workers, Frame Pipe threads) and the single
// writer thread. Standard library only, so it can be unit tested without the WDK.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace lumaidd::driver {

enum class DriverEventLevel : std::uint8_t { Information, Warning, Error };

// Records waiting for the writer. A lifecycle burst (load, adapter, power,
// arrival, commit, SwapChain) is about ten records and the writer drains
// continuously, so 32 only overflows if the writer is stuck. A full queue
// drops the new record. The writer reports the count on its next successful write.
inline constexpr std::size_t kDriverEventQueueCapacity = 32;
// Per-record text in UTF-16 code units, including the terminating NUL.
// Longer input is cut, never rejected.
inline constexpr std::size_t kDriverEventSentenceCapacity = 256;
inline constexpr std::size_t kDriverEventFieldsCapacity = 320;
// Throttle for repeated anomalies (see ShouldReportOccurrence).
inline constexpr std::uint64_t kDriverEventAlwaysReported = 4;

// A repeated anomaly reports occurrences 1..kDriverEventAlwaysReported, then
// only powers of two (8, 16, 32, ...); each record carries its occurrence.
// An IddCx retry loop therefore cannot flood the Application log.
constexpr bool ShouldReportOccurrence(std::uint64_t occurrence) noexcept
{
    return occurrence != 0 &&
        (occurrence <= kDriverEventAlwaysReported || (occurrence & (occurrence - 1)) == 0);
}

// Copies at most N - 1 code units and always terminates. A cut never leaves
// the first half of a UTF-16 surrogate pair at the end.
template <std::size_t N>
constexpr void CopyEventText(std::array<wchar_t, N>& out, std::wstring_view text) noexcept
{
    static_assert(N > 1);
    std::size_t count = text.size() < N - 1 ? text.size() : N - 1;
    if (count < text.size() && count > 0 && text[count - 1] >= 0xD800 && text[count - 1] <= 0xDBFF) {
        --count;
    }
    for (std::size_t i = 0; i < count; ++i) {
        out[i] = text[i];
    }
    out[count] = L'\0';
}

struct DriverEventRecord {
    std::uint16_t id = 0;
    DriverEventLevel level = DriverEventLevel::Information;
    std::array<wchar_t, kDriverEventSentenceCapacity> sentence{};
    std::array<wchar_t, kDriverEventFieldsCapacity> fields{};
};
static_assert(std::is_trivially_copyable_v<DriverEventRecord>);

// Bounded multi-producer, single-consumer queue (D. Vyukov's bounded queue:
// one sequence number per cell). TryPush never waits, allocates or takes a
// lock: it claims a cell with a CAS or reports the queue full. It is safe in
// any callback, including under the driver's own mutexes. Records are taken
// in claim order; a claimed cell that is still being written holds back the
// consumer until its producer publishes it.
class DriverEventQueue {
public:
    static constexpr std::size_t kCapacity = kDriverEventQueueCapacity;

    DriverEventQueue() noexcept
    {
        for (std::size_t i = 0; i < kCapacity; ++i) {
            m_cells[i].sequence.store(i, std::memory_order_relaxed);
        }
    }
    DriverEventQueue(const DriverEventQueue&) = delete;
    DriverEventQueue& operator=(const DriverEventQueue&) = delete;

    // Any thread. False if the queue is closed (not counted) or full (counted).
    bool TryPush(std::uint16_t id, DriverEventLevel level, std::wstring_view sentence,
                 std::wstring_view fields) noexcept
    {
        if (m_closed.load(std::memory_order_acquire)) {
            return false;
        }
        std::size_t position = m_enqueue.load(std::memory_order_relaxed);
        Cell* cell = nullptr;
        for (;;) {
            cell = &m_cells[position % kCapacity];
            const std::size_t sequence = cell->sequence.load(std::memory_order_acquire);
            const auto lag = static_cast<std::ptrdiff_t>(sequence - position);
            if (lag == 0) {
                if (m_enqueue.compare_exchange_weak(position, position + 1, std::memory_order_relaxed)) {
                    break;
                }
            } else if (lag < 0) {
                // The cell still holds a record from one lap earlier: full.
                m_dropped.fetch_add(1, std::memory_order_relaxed);
                return false;
            } else {
                position = m_enqueue.load(std::memory_order_relaxed); // Another producer won the cell.
            }
        }
        DriverEventRecord& record = cell->record;
        record.id = id;
        record.level = level;
        CopyEventText(record.sentence, sentence);
        CopyEventText(record.fields, fields);
        cell->sequence.store(position + 1, std::memory_order_release);
        return true;
    }

    // Single consumer. True means a record was consumed, even if write failed:
    // do not retry its text. Free the cell before the potentially slow write.
    template <typename Write>
    bool TryWriteNext(Write&& write) noexcept
    {
        const std::size_t position = m_dequeue.load(std::memory_order_relaxed);
        Cell& cell = m_cells[position % kCapacity];
        if (cell.sequence.load(std::memory_order_acquire) != position + 1) {
            return false;
        }
        const DriverEventRecord record = cell.record;
        cell.sequence.store(position + kCapacity, std::memory_order_release);
        m_dequeue.store(position + 1, std::memory_order_relaxed);

        // Only this consumer subtracts. A failure leaves the snapshot pending;
        // drops during the write remain pending regardless of its outcome.
        const std::uint64_t drops = UnreportedDrops();
        if (write(record, drops) && drops != 0) {
            m_dropped.fetch_sub(drops, std::memory_order_relaxed);
        }
        return true;
    }

    // Close rejects every later push; records already queued can still be popped.
    void Close() noexcept { m_closed.store(true, std::memory_order_release); }
    void Open() noexcept { m_closed.store(false, std::memory_order_release); }
    bool Closed() const noexcept { return m_closed.load(std::memory_order_acquire); }
    // Queue-full drops not yet acknowledged by a successful write.
    std::uint64_t UnreportedDrops() const noexcept { return m_dropped.load(std::memory_order_relaxed); }

private:
    struct Cell {
        std::atomic<std::size_t> sequence{0};
        DriverEventRecord record{};
    };
    static_assert(std::atomic<std::size_t>::is_always_lock_free);
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);
    // Positions only grow; the modulo indexes correctly even across a wrap.
    static_assert((kCapacity & (kCapacity - 1)) == 0);

    std::array<Cell, kCapacity> m_cells{};
    std::atomic<std::size_t> m_enqueue{0};
    std::atomic<std::size_t> m_dequeue{0};
    std::atomic<std::uint64_t> m_dropped{0};
    std::atomic<bool> m_closed{false};
};

} // namespace lumaidd::driver

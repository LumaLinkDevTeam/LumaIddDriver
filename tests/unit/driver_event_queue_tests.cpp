// SPDX-License-Identifier: MS-PL
// The driver's Event Log queue (driver/driver_event_queue.h). Header-only; no WDK, no Event Log access.
#include "driver_event_queue.h"
#include "test_assert.h"

#include <atomic>
#include <cstdint>
#include <cwchar>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using lumaidd::driver::DriverEventLevel;
using lumaidd::driver::DriverEventQueue;
using lumaidd::driver::DriverEventRecord;
using lumaidd::driver::kDriverEventAlwaysReported;
using lumaidd::driver::kDriverEventFieldsCapacity;
using lumaidd::driver::kDriverEventQueueCapacity;
using lumaidd::driver::kDriverEventSentenceCapacity;
using lumaidd::driver::ShouldReportOccurrence;

static_assert(kDriverEventQueueCapacity == 32);
static_assert(DriverEventQueue::kCapacity == kDriverEventQueueCapacity);

bool Push(DriverEventQueue& queue, std::uint16_t id)
{
    return queue.TryPush(id, DriverEventLevel::Information, L"A sentence.", L"key=value");
}

// Simulate a successful write for tests that only inspect the record payload.
bool Pop(DriverEventQueue& queue, DriverEventRecord& record)
{
    return queue.TryWriteNext([&](const DriverEventRecord& next, std::uint64_t) {
        record = next;
        return true;
    });
}

int TestCapacityBoundary()
{
    auto queue = std::make_unique<DriverEventQueue>();
    for (std::size_t i = 0; i < kDriverEventQueueCapacity; ++i) {
        LUMAIDD_TEST_ASSERT(Push(*queue, static_cast<std::uint16_t>(i + 1)));
    }
    LUMAIDD_TEST_ASSERT(!Push(*queue, 99));
    LUMAIDD_TEST_ASSERT(queue->UnreportedDrops() == 1);

    // One freed cell takes exactly one more record.
    DriverEventRecord record;
    LUMAIDD_TEST_ASSERT(Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(record.id == 1);
    LUMAIDD_TEST_ASSERT(Push(*queue, 100));
    LUMAIDD_TEST_ASSERT(!Push(*queue, 101));

    // The new arrival is behind every record from the original batch.
    for (std::size_t id = 2; id <= kDriverEventQueueCapacity; ++id) {
        LUMAIDD_TEST_ASSERT(Pop(*queue, record));
        LUMAIDD_TEST_ASSERT(record.id == static_cast<std::uint16_t>(id));
    }
    LUMAIDD_TEST_ASSERT(Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(record.id == 100);
    LUMAIDD_TEST_ASSERT(!Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(queue->UnreportedDrops() == 0);
    return EXIT_SUCCESS;
}

struct FakeWriter {
    std::uint16_t id = 0;
    std::uint64_t drops = 0;
    bool succeeds = true;

    bool operator()(const DriverEventRecord& record, std::uint64_t snapshot)
    {
        id = record.id;
        drops = snapshot;
        return succeeds;
    }
};

int TestDropsOnQueuedRecord()
{
    auto queue = std::make_unique<DriverEventQueue>();
    for (std::size_t i = 0; i < kDriverEventQueueCapacity; ++i) {
        LUMAIDD_TEST_ASSERT(Push(*queue, static_cast<std::uint16_t>(i + 1)));
    }
    for (int i = 0; i < 5; ++i) {
        LUMAIDD_TEST_ASSERT(!Push(*queue, 99));
    }
    queue->Close(); // No new producer is needed; even a closed, full queue can report its drops.
    LUMAIDD_TEST_ASSERT(!Push(*queue, 100));
    FakeWriter writer;
    LUMAIDD_TEST_ASSERT(queue->TryWriteNext(writer));
    LUMAIDD_TEST_ASSERT(writer.id == 1 && writer.drops == 5);
    LUMAIDD_TEST_ASSERT(queue->TryWriteNext(writer));
    LUMAIDD_TEST_ASSERT(writer.id == 2 && writer.drops == 0);
    return EXIT_SUCCESS;
}

int TestDropsDuringWrite()
{
    auto queue = std::make_unique<DriverEventQueue>();
    for (std::size_t i = 0; i < kDriverEventQueueCapacity; ++i) {
        LUMAIDD_TEST_ASSERT(Push(*queue, static_cast<std::uint16_t>(i + 1)));
    }
    LUMAIDD_TEST_ASSERT(!Push(*queue, 99));

    // Interleave producers deterministically between taking the snapshot and
    // returning the simulated RPC result. A dequeue has just freed one cell.
    FakeWriter writer;
    bool refilledAndDropped = false;
    const auto interleavedWrite = [&](const DriverEventRecord& record, std::uint64_t snapshot) {
        refilledAndDropped = Push(*queue, 100) && !Push(*queue, 101);
        return writer(record, snapshot);
    };
    writer.succeeds = false;
    LUMAIDD_TEST_ASSERT(queue->TryWriteNext(interleavedWrite));
    LUMAIDD_TEST_ASSERT(refilledAndDropped && writer.id == 1 && writer.drops == 1);
    LUMAIDD_TEST_ASSERT(queue->UnreportedDrops() == 2); // Neither lost the snapshot nor counted the RPC failure.

    writer.succeeds = true;
    LUMAIDD_TEST_ASSERT(queue->TryWriteNext(interleavedWrite));
    LUMAIDD_TEST_ASSERT(refilledAndDropped && writer.id == 2 && writer.drops == 2); // No retry of record 1.
    LUMAIDD_TEST_ASSERT(queue->UnreportedDrops() == 1); // Newer drop wasn't in the successful write.
    LUMAIDD_TEST_ASSERT(queue->TryWriteNext(writer));
    LUMAIDD_TEST_ASSERT(writer.id == 3 && writer.drops == 1);
    LUMAIDD_TEST_ASSERT(queue->TryWriteNext(writer));
    LUMAIDD_TEST_ASSERT(writer.id == 4 && writer.drops == 0);
    return EXIT_SUCCESS;
}

int TestCloseStopsAccepting()
{
    auto queue = std::make_unique<DriverEventQueue>();
    LUMAIDD_TEST_ASSERT(!queue->Closed());
    LUMAIDD_TEST_ASSERT(Push(*queue, 1));
    LUMAIDD_TEST_ASSERT(Push(*queue, 2));
    queue->Close();
    LUMAIDD_TEST_ASSERT(queue->Closed());
    LUMAIDD_TEST_ASSERT(!Push(*queue, 3));
    // A rejection after Close is not a queue-full drop.
    LUMAIDD_TEST_ASSERT(queue->UnreportedDrops() == 0);
    // Records queued before Close can still be drained.
    DriverEventRecord record;
    LUMAIDD_TEST_ASSERT(Pop(*queue, record) && record.id == 1);
    LUMAIDD_TEST_ASSERT(Pop(*queue, record) && record.id == 2);
    LUMAIDD_TEST_ASSERT(!Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(!Push(*queue, 4));
    queue->Open();
    LUMAIDD_TEST_ASSERT(Push(*queue, 5));
    LUMAIDD_TEST_ASSERT(Pop(*queue, record) && record.id == 5);
    return EXIT_SUCCESS;
}

int TestTextTruncation()
{
    auto queue = std::make_unique<DriverEventQueue>();
    DriverEventRecord record;

    const std::wstring longSentence(1000, L'a');
    const std::wstring longFields(1000, L'b');
    LUMAIDD_TEST_ASSERT(queue->TryPush(7, DriverEventLevel::Error, longSentence, longFields));
    LUMAIDD_TEST_ASSERT(Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(record.id == 7 && record.level == DriverEventLevel::Error);
    LUMAIDD_TEST_ASSERT(record.sentence[kDriverEventSentenceCapacity - 1] == L'\0');
    LUMAIDD_TEST_ASSERT(std::wcslen(record.sentence.data()) == kDriverEventSentenceCapacity - 1);
    LUMAIDD_TEST_ASSERT(record.fields[kDriverEventFieldsCapacity - 1] == L'\0');
    LUMAIDD_TEST_ASSERT(std::wcslen(record.fields.data()) == kDriverEventFieldsCapacity - 1);
    LUMAIDD_TEST_ASSERT(longSentence.compare(0, kDriverEventSentenceCapacity - 1, record.sentence.data()) == 0);

    // Exactly the capacity minus the NUL fits whole; one more is cut.
    const std::wstring fits(kDriverEventSentenceCapacity - 1, L'c');
    LUMAIDD_TEST_ASSERT(queue->TryPush(8, DriverEventLevel::Warning, fits, L""));
    LUMAIDD_TEST_ASSERT(Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(record.level == DriverEventLevel::Warning);
    LUMAIDD_TEST_ASSERT(fits == record.sentence.data());
    LUMAIDD_TEST_ASSERT(record.fields[0] == L'\0');

    // A shorter record in a reused cell is terminated right after its text.
    for (std::size_t i = 1; i < kDriverEventQueueCapacity; ++i) {
        LUMAIDD_TEST_ASSERT(Push(*queue, 9));
        LUMAIDD_TEST_ASSERT(Pop(*queue, record));
    }
    LUMAIDD_TEST_ASSERT(queue->TryPush(10, DriverEventLevel::Information, L"short", L"k=v"));
    LUMAIDD_TEST_ASSERT(Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(std::wstring(record.sentence.data()) == L"short");
    LUMAIDD_TEST_ASSERT(std::wstring(record.fields.data()) == L"k=v");

    // A cut never ends on the first half of a surrogate pair.
    std::wstring split(kDriverEventSentenceCapacity - 2, L'd');
    split += L"\xD83D\xDE00tail";
    LUMAIDD_TEST_ASSERT(queue->TryPush(11, DriverEventLevel::Information, split, L""));
    LUMAIDD_TEST_ASSERT(Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(std::wcslen(record.sentence.data()) == kDriverEventSentenceCapacity - 2);
    // A whole pair before the cut is kept.
    std::wstring whole(kDriverEventSentenceCapacity - 3, L'e');
    whole += L"\xD83D\xDE00tail";
    LUMAIDD_TEST_ASSERT(queue->TryPush(12, DriverEventLevel::Information, whole, L""));
    LUMAIDD_TEST_ASSERT(Pop(*queue, record));
    LUMAIDD_TEST_ASSERT(std::wcslen(record.sentence.data()) == kDriverEventSentenceCapacity - 1);
    LUMAIDD_TEST_ASSERT(record.sentence[kDriverEventSentenceCapacity - 2] == static_cast<wchar_t>(0xDE00));
    return EXIT_SUCCESS;
}

int TestWrapAround()
{
    auto queue = std::make_unique<DriverEventQueue>();
    DriverEventRecord record;
    // Many laps over the 32 cells, with a varying fill level.
    std::uint16_t next = 1;
    std::uint16_t expected = 1;
    for (int round = 0; round < 500; ++round) {
        const int batch = 1 + round % static_cast<int>(kDriverEventQueueCapacity);
        for (int i = 0; i < batch; ++i) {
            wchar_t text[32];
            std::swprintf(text, 32, L"record %u", static_cast<unsigned>(next));
            LUMAIDD_TEST_ASSERT(queue->TryPush(next, DriverEventLevel::Information, text, text));
            ++next;
        }
        for (int i = 0; i < batch; ++i) {
            LUMAIDD_TEST_ASSERT(Pop(*queue, record));
            LUMAIDD_TEST_ASSERT(record.id == expected);
            wchar_t text[32];
            std::swprintf(text, 32, L"record %u", static_cast<unsigned>(expected));
            LUMAIDD_TEST_ASSERT(std::wcscmp(record.sentence.data(), text) == 0);
            LUMAIDD_TEST_ASSERT(std::wcscmp(record.fields.data(), text) == 0);
            ++expected;
        }
        LUMAIDD_TEST_ASSERT(!Pop(*queue, record));
    }
    LUMAIDD_TEST_ASSERT(queue->UnreportedDrops() == 0);
    return EXIT_SUCCESS;
}

int TestMultiProducerCounts()
{
    constexpr unsigned kProducers = 4;
    constexpr unsigned kPushesPerProducer = 20000;
    auto queue = std::make_unique<DriverEventQueue>();
    std::atomic<unsigned> running{kProducers};
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> rejected{0};
    std::atomic<bool> intact{true};
    std::uint64_t popped = 0;
    std::uint64_t reportedDrops = 0;

    std::thread consumer([&] {
        std::vector<long long> last(kProducers, -1);
        const auto write = [&](const DriverEventRecord& record, std::uint64_t drops) {
            ++popped;
            unsigned producer = 0;
            unsigned sequence = 0;
            // A torn record would mismatch its id, its two texts or the per-producer order.
            if (swscanf_s(record.sentence.data(), L"p%u n%u", &producer, &sequence) != 2 ||
                producer >= kProducers || record.id != static_cast<std::uint16_t>(producer + 1) ||
                std::wcscmp(record.sentence.data(), record.fields.data()) != 0 ||
                static_cast<long long>(sequence) <= last[producer]) {
                intact.store(false);
            } else {
                last[producer] = sequence;
            }
            if (popped % 7 == 0) {
                return false; // Only count the drops the sink actually received.
            }
            reportedDrops += drops;
            return true;
        };
        for (;;) {
            // Read before draining: everything pushed before the last producer finished is then visible.
            const bool finished = running.load(std::memory_order_acquire) == 0;
            while (queue->TryWriteNext(write)) {
                // Keep draining even when the sink fails.
            }
            if (finished) {
                break;
            }
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> producers;
    for (unsigned p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            for (unsigned n = 0; n < kPushesPerProducer; ++n) {
                wchar_t text[32];
                std::swprintf(text, 32, L"p%u n%u", p, n);
                if (queue->TryPush(static_cast<std::uint16_t>(p + 1), DriverEventLevel::Information, text, text)) {
                    accepted.fetch_add(1, std::memory_order_relaxed);
                } else {
                    rejected.fetch_add(1, std::memory_order_relaxed);
                }
            }
            running.fetch_sub(1, std::memory_order_acq_rel);
        });
    }
    for (auto& producer : producers) {
        producer.join();
    }
    consumer.join();

    LUMAIDD_TEST_ASSERT(intact.load());
    LUMAIDD_TEST_ASSERT(accepted.load() + rejected.load() ==
        static_cast<std::uint64_t>(kProducers) * kPushesPerProducer);
    LUMAIDD_TEST_ASSERT(popped == accepted.load());
    // Every drop is either reported by a successful write or still pending.
    LUMAIDD_TEST_ASSERT(reportedDrops + queue->UnreportedDrops() == rejected.load());
    DriverEventRecord record;
    LUMAIDD_TEST_ASSERT(!Pop(*queue, record));
    return EXIT_SUCCESS;
}

int TestOccurrenceThrottle()
{
    static_assert(kDriverEventAlwaysReported == 4);
    LUMAIDD_TEST_ASSERT(!ShouldReportOccurrence(0));
    for (std::uint64_t n = 1; n <= kDriverEventAlwaysReported; ++n) {
        LUMAIDD_TEST_ASSERT(ShouldReportOccurrence(n));
    }
    LUMAIDD_TEST_ASSERT(!ShouldReportOccurrence(5));
    LUMAIDD_TEST_ASSERT(!ShouldReportOccurrence(7));
    LUMAIDD_TEST_ASSERT(ShouldReportOccurrence(8));
    LUMAIDD_TEST_ASSERT(!ShouldReportOccurrence(9));
    LUMAIDD_TEST_ASSERT(ShouldReportOccurrence(16));
    LUMAIDD_TEST_ASSERT(ShouldReportOccurrence(std::uint64_t{1} << 40));
    LUMAIDD_TEST_ASSERT(!ShouldReportOccurrence((std::uint64_t{1} << 40) + 1));
    // A million repeats yield 4 + 17 records (8 .. 2^19).
    unsigned reported = 0;
    for (std::uint64_t n = 1; n <= 1000000; ++n) {
        reported += ShouldReportOccurrence(n) ? 1u : 0u;
    }
    LUMAIDD_TEST_ASSERT(reported == 21);
    return EXIT_SUCCESS;
}

} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(TestCapacityBoundary() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestDropsOnQueuedRecord() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestDropsDuringWrite() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestCloseStopsAccepting() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestTextTruncation() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestWrapAround() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestMultiProducerCounts() == EXIT_SUCCESS);
    LUMAIDD_TEST_ASSERT(TestOccurrenceThrottle() == EXIT_SUCCESS);
    return EXIT_SUCCESS;
}

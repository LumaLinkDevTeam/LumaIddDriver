// SPDX-License-Identifier: MS-PL
// FrameClient / detail::FrameSession against a scripted fake driver on a real
// named pipe. No GPU, driver or elevation: the fake IFrameResources never
// touches D3D, and the private dial seam skips only the pipe owner check.
#include "frame_session.h"
#include "pipe_channel.h"
#include "test_assert.h"
#include "test_env.h"

#include <array>
#include <cstdint>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

namespace {
using namespace lumaidd::client;
namespace ipc = lumaidd::protocol::ipc;
using lumaidd::driver::pipe::Channel;
using lumaidd::driver::pipe::Handle;
using lumaidd::protocol::AdapterLuid;
using lumaidd::protocol::FrameCompletion;
using lumaidd::protocol::FramePublication;
using lumaidd::protocol::kProtocolVersionMax;
using lumaidd::protocol::kProtocolVersionMin;
using lumaidd::protocol::kSharedTextureSlotCount;
using Msg = ipc::Message;
using Type = ipc::Type;
using Status = ClientStatus;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr DWORD kWait = 2500;
constexpr std::uint16_t kVersion = 1;
constexpr std::uint64_t G = 7;

// A fresh device instance ID per scenario, unique to this process.
std::wstring Id()
{
    static unsigned counter;
    return LR"(SWD\LumaIddTest\FC-)" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++counter);
}

// ---- Fake driver peer (test-only; not a reusable library) ----

// A normal test user cannot create a LocalService/LocalSystem-owned pipe. Only the
// private dial seam replaces the owner check; PublicTrustBoundary covers the real one.
DWORD PeerOwner(HANDLE) noexcept { return ERROR_SUCCESS; }
DWORD SetMessageMode(HANDLE h) noexcept
{
    DWORD mode = PIPE_READMODE_MESSAGE;
    return SetNamedPipeHandleState(h, &mode, nullptr, nullptr) ? ERROR_SUCCESS : GetLastError();
}
detail::DialResult FakeDial(const ipc::PipeName& name, HANDLE& out) noexcept
{
    out = nullptr;
    const HANDLE h = CreateFileW(name.data(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (h == INVALID_HANDLE_VALUE) return detail::DialResult::OpenFailed(GetLastError());
    return {detail::PrepareEndpoint(h, out, PeerOwner, SetMessageMode)};
}

struct Peer {
    explicit Peer(const std::wstring& id) {
        if (!ipc::SetInstanceId(id, instance) || !ipc::MakePipeName(instance, name)) return;
        file = CreateNamedPipeW(name.data(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, nullptr);
    }
    ~Peer() {
        SetEvent(quit.Get());
        if (worker.joinable()) worker.join();
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;
    bool Valid() const { return file != INVALID_HANDLE_VALUE && quit.Get() && done.Get(); }
    template<class F> void Start(F script) {
        worker = std::jthread([this, script = std::move(script)] {
            Channel io(file, quit.Get());
            ok = io.Valid() && script(io);
            SetEvent(done.Get());
        });
    }
    bool Finish() {
        if (WaitForSingleObject(done.Get(), kWait) != WAIT_OBJECT_0) return false;
        if (worker.joinable()) worker.join();
        return ok;
    }
    // Accepts the next connection and checks its Hello (fixed version range, no client capabilities).
    bool Hello(Channel& io) const {
        Msg m{};
        return !io.Connect() && !io.Receive(m, kWait) && m.type == Type::Hello && m.version == ipc::kHandshakeVersion &&
            m.instance == instance && m.hello.minVersion == kProtocolVersionMin &&
            m.hello.maxVersion == kProtocolVersionMax && m.hello.capabilities == 0;
    }
    bool Welcome(Channel& io, ipc::Welcome welcome = {kVersion, kVersion, kVersion, 0}) const {
        Msg m{Type::Welcome};
        m.instance = instance;
        m.welcome = welcome;
        return !io.Send(m, kWait);
    }
    ipc::InstanceId instance{};
    ipc::PipeName name{};
    HANDLE file{INVALID_HANDLE_VALUE};
    Handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)}, done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    bool ok{};
    std::jthread worker;
};

bool ClosedWithoutAck(Channel& io, DWORD timeout = kWait)
{
    Msg m{};
    return detail::Broken(io.Receive(m, timeout));
}
bool Offer(Channel& io, std::uint64_t gen, std::uint8_t nonce = 9)
{
    Msg msg{Type::Resources};
    msg.version = kVersion;
    msg.resources = {gen, 1668, 2420, 87, AdapterLuid{2, -3}, {}};
    for (std::uint32_t i = 0; i < kSharedTextureSlotCount; ++i)
        msg.resources.names[i] = ipc::MakeResourceName(gen, {nonce}, i);
    return !io.Send(msg, kWait);
}
bool GotReady(Channel& io, std::uint64_t gen)
{
    Msg msg{};
    return !io.Receive(msg, kWait) && msg.type == Type::Ready && msg.version == kVersion && msg.readyGeneration == gen;
}
Msg Frame(std::uint64_t gen, std::uint64_t n = 1, std::uint64_t key = 11)
{
    Msg msg{Type::Frame};
    msg.version = kVersion;
    msg.frame = {gen, n, 2, key, key + 1};
    return msg;
}
bool GotComplete(Channel& io, const Msg& frame)
{
    Msg msg{};
    return !io.Receive(msg, kWait) && msg.type == Type::Complete && msg.version == kVersion &&
        ipc::Matches(frame.frame, msg.complete);
}

// ---- Fake resources ----

struct Resources final : IFrameResources {
    unsigned opens{}, resets{}, held{}, released{}, consumed{};
    std::uint64_t generation{};
    bool clean{true};
    ResourceResult Open(const ipc::Resources& r, std::stop_token stop, Deadline end) noexcept override {
        clean = clean && !held && !generation && r.width == 1668 && r.height == 2420 && r.format == 87 &&
                r.adapter == AdapterLuid{2, -3} && ClockOk(stop, end);
        generation = r.generation;
        ++opens;
        held = static_cast<unsigned>(kSharedTextureSlotCount);
        return {};
    }
    ResourceResult Consume(const FramePublication& f, FrameCompletion& ack, std::stop_token stop,
                           Deadline end) noexcept override {
        clean = clean && generation == f.generation && held == kSharedTextureSlotCount && ClockOk(stop, end);
        ++consumed;
        ack = {f.generation, f.frameNumber, f.slotIndex};
        return {};
    }
    void Reset() noexcept override {
        clean = clean && generation != 0;
        ++resets;
        released += held;
        held = 0;
        generation = 0;
    }
    static bool ClockOk(std::stop_token stop, Deadline end) {
        return !stop.stop_requested() && Clock::now() < end;
    }
};

ClientResult Next(detail::FrameSession& client)
{
    const auto end = Clock::now() + std::chrono::milliseconds(kWait);
    do {
        const auto r = client.Poll();
        if (r.status != Status::Idle) return r;
        Sleep(1);
    } while (Clock::now() < end);
    return {Status::Idle};
}

// ---- Scenarios ----

// After kMaxReconnects (3) reconnects within one Connect, Poll returns ReconnectLimit;
// a new Connect starts over.
int ReconnectLimit()
{
    const auto id = Id();
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid());
    Resources resources;
    detail::FrameSession client(resources, FakeDial);
    peer.Start([&](Channel& io) {
        for (unsigned i = 0; i < 4; ++i)
            if (!peer.Hello(io) || !peer.Welcome(io) || !Offer(io, G + i) || !GotReady(io, G + i) ||
                !DisconnectNamedPipe(peer.file)) return false;
        return peer.Hello(io) && peer.Welcome(io) && Offer(io, G + 4) && GotReady(io, G + 4) && ClosedWithoutAck(io);
    });
    LUMAIDD_TEST_ASSERT(client.Connect(id, {}).status == Status::Ready);
    for (unsigned i = 0; i < 3; ++i) LUMAIDD_TEST_ASSERT(Next(client).status == Status::Ready);
    const auto limit = Next(client);
    LUMAIDD_TEST_ASSERT(limit.status == Status::ReconnectLimit && client.Diagnostics().reconnects == 3);
    LUMAIDD_TEST_ASSERT(detail::Broken(limit.win32) && client.Diagnostics().lastDisconnect.status == Status::Disconnected);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::InvalidState && resources.resets == 4 && !resources.held);
    // Connect again: the reconnect counter starts over.
    LUMAIDD_TEST_ASSERT(client.Connect(id, {}).status == Status::Ready && client.Diagnostics().reconnects == 0);
    LUMAIDD_TEST_ASSERT(resources.opens == 5 && resources.generation == G + 4);
    client.Stop();
    LUMAIDD_TEST_ASSERT(peer.Finish() && resources.clean && resources.resets == 5 && !resources.held);
    return 0;
}

// A reconnect that offers the very same Resources (generation and names) is rejected.
int ReplayedOffer()
{
    const auto id = Id();
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid());
    Resources resources;
    detail::FrameSession client(resources, FakeDial);
    peer.Start([&](Channel& io) {
        return peer.Hello(io) && peer.Welcome(io) && Offer(io, G) && GotReady(io, G) &&
            DisconnectNamedPipe(peer.file) && peer.Hello(io) && peer.Welcome(io) && Offer(io, G) &&
            ClosedWithoutAck(io);
    });
    LUMAIDD_TEST_ASSERT(client.Connect(id, {}).status == Status::Ready);
    const auto r = Next(client);
    LUMAIDD_TEST_ASSERT(r.status == Status::ProtocolError && r.win32 == ERROR_INVALID_DATA);
    LUMAIDD_TEST_ASSERT(peer.Finish() && resources.clean && resources.opens == 1 && resources.resets == 1);
    return 0;
}

// A restarted driver may reuse the generation number (with new names) and restart
// frame numbers at 1: neither must be mistaken for a stale frame.
int SameNumberRestart()
{
    const auto id = Id();
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid());
    Resources resources;
    detail::FrameSession client(resources, FakeDial);
    peer.Start([&](Channel& io) {
        const auto first = Frame(G), skipped = Frame(G, 5, 19);
        return peer.Hello(io) && peer.Welcome(io) && Offer(io, G) && GotReady(io, G) &&
            !io.Send(first, kWait) && GotComplete(io, first) &&
            !io.Send(skipped, kWait) && GotComplete(io, skipped) && DisconnectNamedPipe(peer.file) &&
            peer.Hello(io) && peer.Welcome(io) && Offer(io, G, 10) && GotReady(io, G) &&
            !io.Send(first, kWait) && GotComplete(io, first) && ClosedWithoutAck(io);
    });
    LUMAIDD_TEST_ASSERT(client.Connect(id, {}).status == Status::Ready);
    LUMAIDD_TEST_ASSERT(Next(client).status == Status::Completed && Next(client).status == Status::Completed);
    LUMAIDD_TEST_ASSERT(Next(client).status == Status::Ready && resources.opens == 2 && resources.resets == 1);
    LUMAIDD_TEST_ASSERT(Next(client).status == Status::Completed && resources.consumed == 3);
    client.Stop();
    LUMAIDD_TEST_ASSERT(peer.Finish() && resources.clean && resources.resets == 2);
    return 0;
}

// Public client, no pipe: retries the missing endpoint with backoff and gives up
// within the documented ~8 s Connect bound.
int MissingEndpoint()
{
    Resources resources;
    FrameClient client(resources);
    const auto start = Clock::now();
    const auto r = client.Connect(Id(), {});
    const auto elapsed = Clock::now() - start;
    LUMAIDD_TEST_ASSERT(r.status == Status::Timeout && r.win32 == ERROR_TIMEOUT);
    LUMAIDD_TEST_ASSERT(RunningOnCi() || (elapsed >= 7500ms && elapsed < 9s));
    const auto diag = client.Diagnostics();
    LUMAIDD_TEST_ASSERT(diag.lastDialError == ERROR_FILE_NOT_FOUND && diag.reconnects == 0 && !resources.opens);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::InvalidState);
    return 0;
}

// The stop token interrupts the missing-endpoint backoff long before the deadline.
int StopWhileEndpointMissing()
{
    Resources resources;
    FrameClient client(resources);
    std::stop_source stop;
    std::jthread stopper([&] { Sleep(300); stop.request_stop(); });
    const auto start = Clock::now();
    const auto r = client.Connect(Id(), stop.get_token());
    const auto elapsed = Clock::now() - start;
    stopper.join();
    LUMAIDD_TEST_ASSERT(r.status == Status::Stopped && r.win32 == ERROR_OPERATION_ABORTED);
    LUMAIDD_TEST_ASSERT(!resources.opens);
    LUMAIDD_TEST_ASSERT(RunningOnCi() || (elapsed >= 250ms && elapsed < 1500ms));
    // Already stopped: returns at once without dialing.
    LUMAIDD_TEST_ASSERT(client.Connect(Id(), stop.get_token()).status == Status::Stopped);
    return 0;
}

// A static desktop sends no frames: Poll returns Idle without blocking, keeps the one
// resident read across the frame budget, and later still receives the frame.
int StaticDisplay()
{
    const auto id = Id();
    Handle send(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid() && send.Get());
    Resources resources;
    static thread_local unsigned reads;
    reads = 0;
    detail::FrameSession client(resources, FakeDial, [](HANDLE h, bool write, ipc::Packet& p, OVERLAPPED& ov) noexcept {
        if (!write) ++reads;
        return detail::SubmitPipeIo(h, write, p, ov);
    });
    peer.Start([&](Channel& io) {
        HANDLE waits[]{peer.quit.Get(), send.Get()};
        const auto frame = Frame(G);
        return peer.Hello(io) && peer.Welcome(io) && Offer(io, G) && GotReady(io, G) &&
            WaitForMultipleObjects(2, waits, FALSE, 10000) == WAIT_OBJECT_0 + 1 && !io.Send(frame, kWait) &&
            GotComplete(io, frame) && ClosedWithoutAck(io);
    });
    LUMAIDD_TEST_ASSERT(client.Connect(id, {}).status == Status::Ready && reads == 2); // Welcome + Resources.
    reads = 0;
    auto start = Clock::now();
    for (unsigned i = 0; i < 2; ++i) LUMAIDD_TEST_ASSERT(client.Poll().status == Status::Idle && reads == 1);
    LUMAIDD_TEST_ASSERT(Clock::now() - start < 500ms);
    std::this_thread::sleep_for(5050ms); // Longer than the frame budget; the peer sends only on our signal.
    start = Clock::now();
    for (unsigned i = 0; i < 3; ++i) LUMAIDD_TEST_ASSERT(client.Poll().status == Status::Idle && reads == 1);
    LUMAIDD_TEST_ASSERT(Clock::now() - start < 500ms);
    // Delivery by the original pipe read proves it wasn't canceled during the idle interval.
    LUMAIDD_TEST_ASSERT(SetEvent(send.Get()) && Next(client).status == Status::Completed && reads == 1);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::Idle && reads == 2); // Only now the next read is posted.
    client.Stop();
    LUMAIDD_TEST_ASSERT(peer.Finish() && resources.clean && resources.consumed == 1 && resources.resets == 1);
    return 0;
}

// A submitter that borrows the product's packet/OVERLAPPED but never completes them,
// modeling an I/O that ignores cancellation.
struct DeferredIo {
    bool armed{}, write{};
    unsigned submissions{};
    HANDLE event{}, posted{};
    ipc::Packet* packet{};
    OVERLAPPED* ov{};
};
thread_local DeferredIo deferred;
DWORD DeferIo(HANDLE file, bool write, ipc::Packet& p, OVERLAPPED& ov) noexcept
{
    if (deferred.armed && write == deferred.write) {
        ++deferred.submissions;
        deferred.event = ov.hEvent;
        deferred.packet = &p;
        deferred.ov = &ov;
        if (deferred.posted) SetEvent(deferred.posted);
        return ERROR_IO_PENDING;
    }
    return detail::SubmitPipeIo(file, write, p, ov);
}

// The Hello write never completes: Stop interrupts Connect promptly, and the
// borrowed slot is detached (kept alive) instead of freed under the pending I/O.
int PendingHelloWrite()
{
    const auto id = Id();
    Handle posted(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    std::stop_source stop;
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid() && posted.Get());
    peer.Start([&](Channel& io) {
        if (io.Connect() || WaitForSingleObject(posted.Get(), kWait) != WAIT_OBJECT_0) return false;
        stop.request_stop();
        return ClosedWithoutAck(io);
    });
    Resources resources;
    deferred = {};
    deferred.armed = deferred.write = true;
    deferred.posted = posted.Get();
    {
        detail::FrameSession client(resources, FakeDial, DeferIo);
        const auto start = Clock::now();
        LUMAIDD_TEST_ASSERT(client.Connect(id, stop.get_token()).status == Status::Stopped);
        LUMAIDD_TEST_ASSERT(Clock::now() - start < 2s && deferred.submissions == 1 && client.Diagnostics().detachedIo == 1);
        client.Stop();
        client.Stop();
    }
    // After Stop and destruction, a late completer can still use the borrowed objects.
    Msg msg{};
    LUMAIDD_TEST_ASSERT(WaitForSingleObject(deferred.event, 0) == WAIT_TIMEOUT && deferred.ov->hEvent == deferred.event);
    LUMAIDD_TEST_ASSERT(ipc::Decode({deferred.packet->bytes.data(), deferred.packet->size}, msg) &&
                        msg.type == Type::Hello && msg.instance == peer.instance);
    LUMAIDD_TEST_ASSERT(SetEvent(deferred.event) && peer.Finish() && !resources.opens);
    deferred = {};
    return 0;
}

// The driver reads Hello but never answers: Connect times out after the 5 s handshake budget.
int UnansweredWelcome()
{
    const auto id = Id();
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid());
    Resources resources;
    detail::FrameSession client(resources, FakeDial);
    peer.Start([&](Channel& io) { return peer.Hello(io) && ClosedWithoutAck(io, 7500); });
    const auto start = Clock::now();
    const auto r = client.Connect(id, {});
    const auto elapsed = Clock::now() - start;
    LUMAIDD_TEST_ASSERT(r.status == Status::Timeout && r.win32 == ERROR_TIMEOUT);
    LUMAIDD_TEST_ASSERT(RunningOnCi() || (elapsed >= 4500ms && elapsed < 6500ms));
    LUMAIDD_TEST_ASSERT(peer.Finish() && !resources.opens && client.Diagnostics().reconnects == 0);
    return 0;
}

// The driver never reads Complete: once the pipe buffer is full, writing Complete
// times out within the frame budget instead of blocking forever.
int UnreadCompletions()
{
    const auto id = Id();
    Handle next(CreateEventW(nullptr, FALSE, FALSE, nullptr)), sent(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid() && next.Get() && sent.Get());
    Resources resources;
    detail::FrameSession client(resources, FakeDial); // Real overlapped writes, no injected submitter.
    peer.Start([&](Channel& io) {
        if (!peer.Hello(io) || !peer.Welcome(io) || !Offer(io, G) || !GotReady(io, G)) return false;
        HANDLE waits[]{peer.quit.Get(), next.Get()};
        for (std::uint64_t n = 1; ; ++n) {
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, 8000);
            if (w == WAIT_OBJECT_0) return true;
            if (w != WAIT_OBJECT_0 + 1 || io.Send(Frame(G, n, 2 * n + 1), kWait) || !SetEvent(sent.Get())) return false;
            // Intentionally never read Complete; queue one frame only when asked.
        }
    });
    LUMAIDD_TEST_ASSERT(client.Connect(id, {}).status == Status::Ready);
    DWORD quota{}; // CreateNamedPipe sizes are advisory; use the server's actual inbound quota.
    LUMAIDD_TEST_ASSERT(GetNamedPipeInfo(peer.file, nullptr, nullptr, &quota, nullptr) && quota && quota <= 1024 * 1024);
    ClientResult r{};
    for (unsigned i = 0; i < quota / ipc::kHeaderBytes + 2; ++i) {
        LUMAIDD_TEST_ASSERT(SetEvent(next.Get()) && WaitForSingleObject(sent.Get(), kWait) == WAIT_OBJECT_0);
        const auto start = Clock::now();
        r = Next(client);
        if (r.status == Status::Completed) continue;
        const auto elapsed = Clock::now() - start;
        LUMAIDD_TEST_ASSERT(resources.consumed == i + 1); // The timeout was writing Complete, not reading Frame.
        LUMAIDD_TEST_ASSERT(r.status == Status::Timeout && r.win32 == ERROR_TIMEOUT);
        LUMAIDD_TEST_ASSERT(RunningOnCi() || (elapsed >= 4500ms && elapsed < 6500ms));
        break;
    }
    LUMAIDD_TEST_ASSERT(r.status == Status::Timeout && resources.consumed > 1 && resources.resets == 1);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::InvalidState);
    SetEvent(peer.quit.Get());
    LUMAIDD_TEST_ASSERT(peer.Finish());
    return 0;
}

// Stop while the Welcome read is outstanding.
int StopDuringHandshake()
{
    const auto id = Id();
    Handle posted(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    std::stop_source stop;
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid() && posted.Get());
    Resources resources;
    static thread_local HANDLE notify;
    notify = posted.Get();
    detail::FrameSession client(resources, FakeDial, [](HANDLE h, bool write, ipc::Packet& p, OVERLAPPED& ov) noexcept {
        const auto e = detail::SubmitPipeIo(h, write, p, ov);
        if (!write && e == ERROR_IO_PENDING) SetEvent(notify);
        return e;
    });
    peer.Start([&](Channel& io) {
        if (!peer.Hello(io) || WaitForSingleObject(posted.Get(), kWait) != WAIT_OBJECT_0) return false;
        stop.request_stop(); // The actual Welcome read is outstanding.
        stop.request_stop();
        return ClosedWithoutAck(io);
    });
    const auto start = Clock::now();
    const auto r = client.Connect(id, stop.get_token());
    LUMAIDD_TEST_ASSERT(r.status == Status::Stopped && r.win32 == ERROR_OPERATION_ABORTED);
    LUMAIDD_TEST_ASSERT(Clock::now() - start < 2s);
    LUMAIDD_TEST_ASSERT(peer.Finish() && !resources.opens && client.Diagnostics().reconnects == 0);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::InvalidState);
    return 0;
}

// Stop requested while a resident frame read is outstanding; Stop is idempotent.
int StopActive()
{
    const auto id = Id();
    std::stop_source stop;
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid());
    Resources resources;
    detail::FrameSession client(resources, FakeDial);
    peer.Start([&](Channel& io) {
        return peer.Hello(io) && peer.Welcome(io) && Offer(io, G) && GotReady(io, G) && ClosedWithoutAck(io);
    });
    LUMAIDD_TEST_ASSERT(client.Connect(id, stop.get_token()).status == Status::Ready);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::Idle); // Real resident read, no message sent.
    stop.request_stop();
    const auto r = client.Poll();
    LUMAIDD_TEST_ASSERT(r.status == Status::Stopped && r.win32 == ERROR_OPERATION_ABORTED);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::InvalidState && !resources.consumed);
    client.Stop();
    client.Stop();
    LUMAIDD_TEST_ASSERT(peer.Finish() && resources.clean && resources.resets == 1 && !resources.held);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::InvalidState && client.Diagnostics().detachedIo == 0);
    return 0;
}

// Driver range does not overlap the client's: VersionMismatch, no Ready, no retry.
// Both the documented selected version 0 and a selection outside the client's own
// range are rejected.
int VersionMismatch(std::uint16_t selected)
{
    constexpr std::uint16_t kDriverMin = kProtocolVersionMax + 1, kDriverMax = kProtocolVersionMax + 2;
    constexpr std::uint32_t kCaps = 0x5u;
    const auto id = Id();
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid());
    Resources resources;
    detail::FrameSession client(resources, FakeDial);
    peer.Start([&](Channel& io) {
        return peer.Hello(io) && peer.Welcome(io, {selected, kDriverMin, kDriverMax, kCaps}) && ClosedWithoutAck(io);
    });
    const auto r = client.Connect(id, {});
    LUMAIDD_TEST_ASSERT(r.status == Status::VersionMismatch && r.win32 == ERROR_REVISION_MISMATCH);
    const auto diag = client.Diagnostics();
    LUMAIDD_TEST_ASSERT(diag.protocolVersion == 0 && diag.driverCapabilities == kCaps && diag.reconnects == 0);
    LUMAIDD_TEST_ASSERT(peer.Finish() && !resources.opens && client.Poll().status == Status::InvalidState);
    return 0;
}

// Diagnostics report the negotiated version and the driver's capability bits; bits
// the client does not know are ignored rather than rejected.
int NegotiatedDiagnostics()
{
    constexpr std::uint32_t kUnknownCaps = 0xffffffffu;
    const auto id = Id();
    Peer peer(id);
    LUMAIDD_TEST_ASSERT(peer.Valid());
    Resources resources;
    detail::FrameSession client(resources, FakeDial);
    LUMAIDD_TEST_ASSERT(client.Diagnostics().protocolVersion == 0 && client.Diagnostics().driverCapabilities == 0);
    peer.Start([&](Channel& io) {
        // The driver implements versions 1..3 and selects the client's highest.
        const auto frame = Frame(G);
        return peer.Hello(io) && peer.Welcome(io, {kVersion, kVersion, 3, kUnknownCaps}) && Offer(io, G) &&
            GotReady(io, G) && !io.Send(frame, kWait) && GotComplete(io, frame) && ClosedWithoutAck(io);
    });
    LUMAIDD_TEST_ASSERT(client.Connect(id, {}).status == Status::Ready);
    auto diag = client.Diagnostics();
    LUMAIDD_TEST_ASSERT(diag.protocolVersion == kVersion && diag.driverCapabilities == kUnknownCaps);
    LUMAIDD_TEST_ASSERT(Next(client).status == Status::Completed);
    client.Stop();
    diag = client.Diagnostics();
    LUMAIDD_TEST_ASSERT(diag.protocolVersion == 0); // No current session.
    LUMAIDD_TEST_ASSERT(peer.Finish() && resources.clean && resources.consumed == 1 && resources.resets == 1);
    return 0;
}

// The public client checks the pipe owner before sending Hello: a pipe created by this
// (non-service) process is rejected as UntrustedOwner instead of timing out.
int PublicTrustBoundary()
{
    const auto id = Id();
    Peer peer(id); // No script: nobody would ever answer Hello.
    LUMAIDD_TEST_ASSERT(peer.Valid());
    Resources resources;
    FrameClient client(resources);
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::InvalidState); // Before any Connect.
    LUMAIDD_TEST_ASSERT(client.Diagnostics().reconnects == 0 && client.Diagnostics().protocolVersion == 0);
    client.Stop();
    client.Stop();
    LUMAIDD_TEST_ASSERT(client.Connect(L"invalid", {}).status == Status::InvalidInstance);
    const auto start = Clock::now();
    const auto r = client.Connect(id, {});
    LUMAIDD_TEST_ASSERT(r.status == Status::UntrustedOwner && r.win32 == ERROR_ACCESS_DENIED);
    LUMAIDD_TEST_ASSERT(Clock::now() - start < 2s);
    LUMAIDD_TEST_ASSERT(!resources.opens && client.Diagnostics().reconnects == 0 &&
                        client.Diagnostics().lastDialError == ERROR_ACCESS_DENIED);
    DWORD available{};
    const bool peeked = PeekNamedPipe(peer.file, nullptr, 0, nullptr, &available, nullptr) != FALSE;
    LUMAIDD_TEST_ASSERT(!peeked || available == 0); // No Hello was sent to the untrusted pipe.
    client.Stop();
    LUMAIDD_TEST_ASSERT(client.Poll().status == Status::InvalidState);
    return 0;
}
} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(PublicTrustBoundary() == 0);
    LUMAIDD_TEST_ASSERT(NegotiatedDiagnostics() == 0);
    LUMAIDD_TEST_ASSERT(VersionMismatch(0) == 0 && VersionMismatch(kProtocolVersionMax + 1) == 0);
    LUMAIDD_TEST_ASSERT(ReconnectLimit() == 0 && ReplayedOffer() == 0 && SameNumberRestart() == 0);
    LUMAIDD_TEST_ASSERT(StopWhileEndpointMissing() == 0 && MissingEndpoint() == 0);
    LUMAIDD_TEST_ASSERT(StaticDisplay() == 0);
    LUMAIDD_TEST_ASSERT(PendingHelloWrite() == 0);
    LUMAIDD_TEST_ASSERT(UnansweredWelcome() == 0 && UnreadCompletions() == 0);
    LUMAIDD_TEST_ASSERT(StopDuringHandshake() == 0 && StopActive() == 0);
    return 0;
}

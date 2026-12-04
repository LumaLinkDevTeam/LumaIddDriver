// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#include "frame_session.h"

#include <algorithm>
#include <new>

namespace lumaidd::client::detail {
namespace {
namespace ipc = protocol::ipc;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Status = ClientStatus;
constexpr auto kNegotiationBudget = 8s; // includes missing/busy endpoint, backoff and repeated handshakes
constexpr auto kHandshake = 5s;
constexpr auto kFrameBudget = 5s;
constexpr auto kBackoff = 80ms;
constexpr auto kCloseGrace = 16ms; // One shared teardown grace, also clamped to each I/O's original deadline.
constexpr ClientResult kOk{Status::Ready};
constexpr ClientResult kTimeout{Status::Timeout, ERROR_TIMEOUT};
constexpr ClientResult kStopped{Status::Stopped, ERROR_OPERATION_ABORTED};
constexpr ClientResult kInvalid{Status::ProtocolError, ERROR_INVALID_DATA};
constexpr ClientResult kVersionMismatch{Status::VersionMismatch, ERROR_REVISION_MISMATCH};

DWORD Remaining(Deadline end) noexcept
{
    const auto now = Clock::now();
    return end <= now ? 0 : static_cast<DWORD>(std::chrono::ceil<std::chrono::milliseconds>(end - now).count());
}

ClientResult PipeError(DWORD error) noexcept
{
    if (Broken(error)) return {Status::Disconnected, error};
    if (error == ERROR_MORE_DATA) return {Status::ProtocolError, error};
    return {Status::SystemError, error};
}

// Before acknowledging, reject input that is already queued out of turn. Never send probes.
ClientResult ExpectQuiet(HANDLE file) noexcept
{
    DWORD available{};
    if (!PeekNamedPipe(file, nullptr, 0, nullptr, &available, nullptr)) return PipeError(GetLastError());
    return available ? kInvalid : kOk;
}
void Close(HANDLE& h) noexcept
{
    if (h) CloseHandle(h);
    h = nullptr;
}
} // namespace

void FrameSession::Drop() noexcept
{
    // Microsoft, "CancelIoEx": cancellation (even ERROR_NOT_FOUND) isn't a
    // completion notification. Close the pipe, but not memory/events still borrowed
    // by an IRP. Each manual-reset hEvent denotes only its own operation ("OVERLAPPED
    // structure"); after CloseHandle observe that event, never query the stale file.
    if (m_read && m_read->pending) CancelIoEx(m_file, &m_read->ov);
    if (m_write && m_write->pending) CancelIoEx(m_file, &m_write->ov);
    Close(m_file);
    const auto closeEnd = Clock::now() + kCloseGrace;
    auto retire = [&](std::unique_ptr<IoSlot>& slot) {
        if (slot && slot->pending && WaitForSingleObject(slot->ov.hEvent,
                Remaining(std::min(closeEnd, slot->end.value_or(closeEnd)))) != WAIT_OBJECT_0) {
            // No completion proof: leave just this self-contained allocation + event
            // alive for process lifetime. No pipe, resource references or waiter thread.
            // At most two slots per connection, (1 + kMaxReconnects) connections per Connect.
            (void)slot.release();
            ++m_diagnostics.detachedIo;
        } else {
            slot.reset();
        }
    };
    retire(m_read);
    retire(m_write);
    if (m_openCalled) m_resources.Reset();
    m_openCalled = false;
    m_version = 0;
    m_diagnostics.protocolVersion = 0;
    m_generation = m_lastFrame = m_lastKey = 0;
}
void FrameSession::Stop() noexcept
{
    Drop();
    Close(m_stopEvent);
    m_stop = {};
    m_seen = {};
    m_seenCount = 0;
}

DWORD SubmitPipeIo(HANDLE file, bool write, ipc::Packet& p, OVERLAPPED& ov) noexcept
{
    const BOOL immediate = write ? WriteFile(file, p.bytes.data(), static_cast<DWORD>(p.size), nullptr, &ov)
                                 : ReadFile(file, p.bytes.data(), static_cast<DWORD>(p.bytes.size()), nullptr, &ov);
    return immediate ? ERROR_SUCCESS : GetLastError();
}

ClientResult FrameSession::EnsureSlot(std::unique_ptr<IoSlot>& slot) noexcept
{
    if (slot) return kOk;
    slot.reset(new (std::nothrow) IoSlot);
    if (!slot) return {Status::SystemError, ERROR_OUTOFMEMORY};
    slot->ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return slot->ov.hEvent ? kOk : ClientResult{Status::SystemError, GetLastError()};
}

ClientResult FrameSession::Transfer(IoSlot& io, bool write) noexcept
{
    HANDLE waits[]{m_stopEvent, io.ov.hEvent};
    auto cancel = [&](ClientResult reason) {
        if (io.pending) {
            CancelIoEx(m_file, &io.ov);
            // MSDN CancelIoEx: even a successful cancel can race normal completion.
            // Wait only inside the original budget, never through stop. If not yet
            // signaled, leave the entire slot pending for Drop; don't trust cancel's result.
            const DWORD ms = m_stop.stop_requested() || !io.end ? 0 : Remaining(*io.end);
            HANDLE drain[]{io.ov.hEvent, m_stopEvent};
            if (WaitForMultipleObjects(2, drain, FALSE, ms) == WAIT_OBJECT_0) io.pending = false;
        }
        return reason;
    };
    if (m_stop.stop_requested()) return cancel(kStopped);
    if (io.end && !Remaining(*io.end)) return cancel(kTimeout);
    if (!io.pending) {
        io.ov = {};
        io.ov.hEvent = waits[1];
        if (!ResetEvent(io.ov.hEvent)) return {Status::SystemError, GetLastError()};
        const DWORD error = m_submit(m_file, write, io.packet, io.ov);
        if (error != ERROR_SUCCESS && error != ERROR_IO_PENDING) return PipeError(error);
        io.pending = error == ERROR_IO_PENDING;
    }
    if (io.pending) {
        const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, io.end ? Remaining(*io.end) : 0);
        if (wait == WAIT_OBJECT_0) return cancel(kStopped);
        if (wait == WAIT_TIMEOUT) {
            if (!io.end) return {Status::Idle}; // Still borrowed; next Poll observes this same event.
            return cancel(kTimeout);
        }
        if (wait != WAIT_OBJECT_0 + 1) return cancel({Status::SystemError,
            wait == WAIT_FAILED ? GetLastError() : ERROR_GEN_FAILURE});
        io.pending = false;
    }
    // A resident frame read cannot distinguish idle from data whose transfer has not
    // completed yet. Start the one validation/Consume/Complete budget when completion
    // is observed, never when the read was submitted.
    if (!io.end) io.end = Clock::now() + kFrameBudget;
    // Microsoft GetOverlappedResult: FALSE requests the byte count/status without waiting.
    DWORD count{};
    if (!GetOverlappedResult(m_file, &io.ov, &count, FALSE)) return PipeError(GetLastError());
    if (write && count != io.packet.size) return {Status::SystemError, ERROR_WRITE_FAULT};
    io.packet.size = count;
    return kOk;
}

ClientResult FrameSession::Read(ipc::Message& msg, std::optional<Deadline> end) noexcept
{
    auto r = EnsureSlot(m_read);
    if (r.status != Status::Ready) return r;
    if (!m_read->pending) m_read->end = end;
    r = Transfer(*m_read, false);
    // A successful zero-byte pipe read is a message too: Decode rejects its missing header.
    if (r.status == Status::Ready && !ipc::Decode({m_read->packet.bytes.data(), m_read->packet.size}, msg)) return kInvalid;
    return r;
}
ClientResult FrameSession::Write(const ipc::Message& msg, Deadline end) noexcept
{
    const auto r = EnsureSlot(m_write);
    if (r.status != Status::Ready) return r;
    if (m_write->pending) return {Status::InvalidState}; // Never overwrite a borrowed packet.
    if (!ipc::Encode(msg, m_write->packet)) return kInvalid;
    m_write->end = end;
    return Transfer(*m_write, true);
}

ClientResult FrameSession::Handshake(Deadline end) noexcept
{
    ipc::Message msg{ipc::Type::Hello};
    msg.instance = m_instance;
    msg.hello = {protocol::kProtocolVersionMin, protocol::kProtocolVersionMax, 0};
    auto r = Write(msg, end);
    if (r.status != Status::Ready) return r;
    r = Read(msg, end);
    if (r.status != Status::Ready) return r;
    if (msg.type != ipc::Type::Welcome || msg.instance != m_instance) return kInvalid;
    m_diagnostics.driverCapabilities = msg.welcome.capabilities; // Unknown bits are ignored.
    const auto selected = msg.welcome.selectedVersion;
    // Selected version 0 means no common version; the driver then closes the pipe. A
    // version outside our own range is not something this client can speak either way.
    if (selected < protocol::kProtocolVersionMin || selected > protocol::kProtocolVersionMax)
        return kVersionMismatch;
    m_version = selected;
    m_diagnostics.protocolVersion = selected;
    r = Read(msg, end);
    if (r.status != Status::Ready) return r;
    if (msg.type != ipc::Type::Resources || msg.version != m_version) return kInvalid;
    const auto& offer = msg.resources;
    if (m_seenCount >= m_seen.size()) return kInvalid;
    for (std::size_t i = 0; i < m_seenCount; ++i)
        if (offer.names[0] == m_seen[i]) return kInvalid;
    m_seen[m_seenCount++] = offer.names[0];
    if (m_stop.stop_requested()) return kStopped;
    if (!Remaining(end)) return kTimeout;
    m_openCalled = true;
    const auto opened = m_resources.Open(offer, m_stop, end);
    if (opened.fault != ResourceFault::None) {
        m_diagnostics.lastOpenFailure = opened;
        if (m_stop.stop_requested()) return {Status::Stopped, ERROR_OPERATION_ABORTED, opened};
        // Only a failed OpenSharedResourceByName is ambiguous (the driver may have just
        // invalidated the generation). Inspect the same, STILL OPEN connection. A successful
        // empty peek is NOT evidence of disconnect, nor proof that the resources remain
        // valid. Do not send test data.
        if (opened.fault == ResourceFault::OpenByName &&
            !PeekNamedPipe(m_file, nullptr, 0, nullptr, nullptr, nullptr)) {
            const DWORD error = GetLastError();
            return {Broken(error) ? Status::Disconnected : Status::ResourceError, error, opened};
        }
        return {Status::ResourceError, 0, opened};
    }
    r = ExpectQuiet(m_file);
    if (r.status != Status::Ready) return r;
    ipc::Message ready{ipc::Type::Ready};
    ready.version = m_version;
    ready.readyGeneration = offer.generation;
    r = Write(ready, end);
    if (r.status == Status::Ready) m_generation = offer.generation;
    return r;
}

ClientResult FrameSession::OneFrame() noexcept
{
    ipc::Message msg{};
    auto r = Read(msg, std::nullopt); // Only Poll posts/observes the next read, never Ready or Complete.
    if (r.status != Status::Ready) return r;
    const auto end = *m_read->end; // Latched on completion, before decoding.
    const auto& frame = msg.frame;
    // The driver allocates the acquire and release keys of one frame consecutively. This
    // is not a codec rule. Superseded publications can leave gaps between frames.
    if (msg.type != ipc::Type::Frame || msg.version != m_version || frame.generation != m_generation ||
        frame.frameNumber <= m_lastFrame || frame.acquireKey <= m_lastKey ||
        frame.releaseKey <= frame.acquireKey || frame.releaseKey != frame.acquireKey + 1) return kInvalid;
    if (m_stop.stop_requested()) return kStopped;
    if (!Remaining(end)) return kTimeout;
    ipc::Message ack{ipc::Type::Complete};
    ack.version = m_version;
    const auto consumed = m_resources.Consume(frame, ack.complete, m_stop, end);
    if (m_stop.stop_requested()) {
        // A stop-token abort inside Consume is reported as HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED)
        // (FrameReceiver does not count it). That is a normal stop, not a resource fault: report none.
        // Any other result, including a real fault that raced with the stop, is carried as is.
        constexpr auto kAborted = static_cast<std::uint32_t>(HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
        const bool plainAbort = consumed.fault != ResourceFault::None && consumed.detail == kAborted;
        return {Status::Stopped, ERROR_OPERATION_ABORTED, plainAbort ? ResourceResult{} : consumed};
    }
    if (consumed.fault != ResourceFault::None) return {Status::ResourceError, 0, consumed};
    if (!ipc::Matches(frame, ack.complete)) return kInvalid;
    r = ExpectQuiet(m_file);
    if (r.status != Status::Ready) return r;
    r = Write(ack, end);
    if (r.status != Status::Ready) return r;
    m_lastFrame = frame.frameNumber;
    m_lastKey = frame.releaseKey;
    return {Status::Completed};
}

ClientResult FrameSession::Pause(Deadline end) noexcept
{
    const auto wait = WaitForSingleObject(m_stopEvent, Remaining(std::min(end, Clock::now() + kBackoff)));
    if (wait == WAIT_OBJECT_0) return kStopped;
    if (wait != WAIT_TIMEOUT) return {Status::SystemError, GetLastError()};
    return Remaining(end) ? kOk : kTimeout;
}

ClientResult FrameSession::Negotiate(Deadline end, bool retry) noexcept
{
    for (;;) {
        if (m_stop.stop_requested()) return kStopped;
        if (!Remaining(end)) return kTimeout;
        if (retry) {
            if (m_diagnostics.reconnects >= kMaxReconnects) {
                auto limit = m_diagnostics.lastDisconnect;
                limit.status = Status::ReconnectLimit;
                return limit;
            }
            ++m_diagnostics.reconnects;
            const auto pause = Pause(end);
            if (pause.status != Status::Ready) return pause;
            retry = false;
        }
        const auto dial = m_dial(m_name, m_file);
        auto r = dial.result;
        if (r.status != Status::Ready) m_diagnostics.lastDialError = r.win32;
        if (dial.endpointUnavailable) {
            // No connected session yet. Do not spin or restart the total deadline.
            const auto pause = Pause(end);
            if (pause.status != Status::Ready) return pause;
            continue;
        }
        if (r.status == Status::Ready) r = Handshake(std::min(end, Clock::now() + kHandshake));
        // Only a disconnect is retried; VersionMismatch and every other failure end the attempt.
        if (r.status != Status::Disconnected) return r;
        m_diagnostics.lastDisconnect = r;
        Drop();
        retry = true;
    }
}

ClientResult FrameSession::Connect(std::wstring_view id, std::stop_token stop) noexcept
{
    const auto end = Clock::now() + kNegotiationBudget; // Includes retiring a previous connection, if any.
    Stop();
    const auto detached = m_diagnostics.detachedIo;
    m_diagnostics = {};
    m_diagnostics.detachedIo = detached;
    if (!ipc::SetInstanceId(id, m_instance) || !ipc::MakePipeName(m_instance, m_name))
        return {Status::InvalidInstance, ERROR_INVALID_PARAMETER};
    m_stop = stop;
    if (m_stop.stop_requested()) return kStopped;
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_stopEvent) return {Status::SystemError, GetLastError()};
    ClientResult r;
    {
        std::stop_callback wake(m_stop, [this] { SetEvent(m_stopEvent); });
        r = Negotiate(end, false);
        if (m_stop.stop_requested() && r.status == Status::Ready) r = kStopped;
    }
    if (r.status != Status::Ready) Stop();
    return r;
}

ClientResult FrameSession::Poll() noexcept
{
    if (!m_generation) return {Status::InvalidState};
    ClientResult r;
    {
        std::stop_callback wake(m_stop, [this] { SetEvent(m_stopEvent); });
        r = OneFrame();
        if (r.status == Status::Disconnected) {
            m_diagnostics.lastDisconnect = r;
            Drop();
            r = Negotiate(Clock::now() + kNegotiationBudget, true);
        }
        if (m_stop.stop_requested() && (r.status == Status::Idle || r.status == Status::Completed ||
                                        r.status == Status::Ready)) r = kStopped;
    }
    if (r.status != Status::Idle && r.status != Status::Completed && r.status != Status::Ready) Stop();
    return r;
}
} // namespace lumaidd::client::detail

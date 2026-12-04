// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#pragma once

#include "lumaidd/client/frame_client.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <memory>
#include <optional>

namespace lumaidd::client::detail {
// Private boundary: returns ownership of ONE connected message-mode handle on success.
// The public client always binds OpenTrustedEndpoint. No public endpoint/ACL override.
struct DialResult {
    ClientResult result;
    bool endpointUnavailable{}; // Only CreateFileW can request the missing/busy endpoint backoff.
    static DialResult OpenFailed(DWORD e) noexcept {
        return {{ClientStatus::SystemError, e}, e == ERROR_FILE_NOT_FOUND || e == ERROR_PIPE_BUSY};
    }
};
using Dial = DialResult (*)(const protocol::ipc::PipeName&, HANDLE&) noexcept;
DialResult OpenTrustedEndpoint(const protocol::ipc::PipeName&, HANDLE&) noexcept;
using PrepareStep = DWORD (*)(HANDLE) noexcept;
ClientResult PrepareEndpoint(HANDLE opened, HANDLE& out, PrepareStep checkOwner, PrepareStep setMode) noexcept;
inline bool Broken(DWORD error) noexcept {
    return error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_NO_DATA;
}

// Private submission boundary. ERROR_IO_PENDING borrows the packet and OVERLAPPED until
// completion signals its dedicated manual-reset event, including after cancellation.
using SubmitIo = DWORD (*)(HANDLE, bool write, protocol::ipc::Packet&, OVERLAPPED&) noexcept;
DWORD SubmitPipeIo(HANDLE, bool write, protocol::ipc::Packet&, OVERLAPPED&) noexcept;

// On the sole owner thread: dial -> handshake (version negotiation) -> opening -> Ready ->
// (one Consume, one Complete)*. Drop invalidates the pipe and resets even a partially opened
// offer; only a fresh handshake may transition back to Ready. One I/O slot per direction.
//
// Within a connection, retired offers, duplicate and reordered frames are rejected.
// Reconnection carries neither delivery state nor pending acknowledgments: protocol
// version 1 has no per-frame nonce, so identical Frame bytes resent by a trusted peer on a
// new pipe are only rejected through the generation check of the new offer.
class FrameSession final {
public:
    FrameSession(IFrameResources& resources, Dial dial, SubmitIo submit = SubmitPipeIo) noexcept
        : m_resources(resources), m_dial(dial), m_submit(submit) {}
    ~FrameSession() { Stop(); }
    FrameSession(const FrameSession&) = delete;
    FrameSession& operator=(const FrameSession&) = delete;
    ClientResult Connect(std::wstring_view id, std::stop_token stop) noexcept;
    ClientResult Poll() noexcept;
    void Stop() noexcept;
    ClientDiagnostics Diagnostics() const noexcept { return m_diagnostics; }
private:
    ClientResult Negotiate(Deadline end, bool retry) noexcept;
    ClientResult Handshake(Deadline end) noexcept;
    ClientResult OneFrame() noexcept;
    ClientResult Write(const protocol::ipc::Message& msg, Deadline end) noexcept;
    ClientResult Read(protocol::ipc::Message& msg, std::optional<Deadline> end) noexcept;
    struct IoSlot {
        OVERLAPPED ov{};
        protocol::ipc::Packet packet{};
        std::optional<Deadline> end; // Absent only while waiting for the next frame message.
        bool pending{};
        ~IoSlot() { if (ov.hEvent) CloseHandle(ov.hEvent); }
    };
    static ClientResult EnsureSlot(std::unique_ptr<IoSlot>& slot) noexcept;
    ClientResult Transfer(IoSlot& io, bool write) noexcept;
    ClientResult Pause(Deadline end) noexcept;
    void Drop() noexcept;

    IFrameResources& m_resources;
    const Dial m_dial;
    const SubmitIo m_submit;
    protocol::ipc::InstanceId m_instance{};
    protocol::ipc::PipeName m_name{};
    std::stop_token m_stop;
    HANDLE m_file{}, m_stopEvent{};
    std::unique_ptr<IoSlot> m_read, m_write;
    bool m_openCalled{};
    std::uint16_t m_version{}; // Negotiated version of the current connection, 0 before Welcome.
    std::uint64_t m_generation{}, m_lastFrame{}, m_lastKey{};
    static constexpr unsigned kMaxReconnects = 3;
    // Generation numbers can restart with the driver host. Slot zero's canonical name
    // identifies the whole offer (generation AND nonce); never accept a retired offer.
    std::array<protocol::ipc::ResourceName, 1 + kMaxReconnects> m_seen{};
    std::size_t m_seenCount{};
    ClientDiagnostics m_diagnostics{};
};
} // namespace lumaidd::client::detail

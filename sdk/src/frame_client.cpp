// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#include "frame_session.h"

#include <aclapi.h>
#include <new>

namespace lumaidd::client {
namespace detail {
namespace {
// The pipe must be created by the driver host (LocalService) or LocalSystem. Anything
// else is a process squatting the pipe name.
DWORD CheckOwner(HANDLE h) noexcept
{
    PSID owner{};
    PSECURITY_DESCRIPTOR sd{};
    const DWORD error = GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                                        nullptr, nullptr, nullptr, &sd);
    const bool trusted = !error && owner &&
        (IsWellKnownSid(owner, WinLocalServiceSid) || IsWellKnownSid(owner, WinLocalSystemSid));
    if (sd) LocalFree(sd);
    return error ? error : (trusted ? ERROR_SUCCESS : ERROR_ACCESS_DENIED);
}
DWORD SetMessageMode(HANDLE h) noexcept
{
    DWORD mode = PIPE_READMODE_MESSAGE;
    return SetNamedPipeHandleState(h, &mode, nullptr, nullptr) ? ERROR_SUCCESS : GetLastError();
}
} // namespace

ClientResult PrepareEndpoint(HANDLE opened, HANDLE& out, PrepareStep checkOwner, PrepareStep setMode) noexcept
{
    out = nullptr;
    DWORD error = checkOwner(opened);
    if (!error) error = setMode(opened);
    if (error) {
        CloseHandle(opened); // Never hand an unverified or partially prepared connection to Hello.
        if (Broken(error)) return {ClientStatus::Disconnected, error};
        if (error == ERROR_ACCESS_DENIED) return {ClientStatus::UntrustedOwner, error};
        return {ClientStatus::SystemError, error};
    }
    out = opened;
    return {ClientStatus::Ready};
}

DialResult OpenTrustedEndpoint(const protocol::ipc::PipeName& name, HANDLE& file) noexcept
{
    file = nullptr;
    // SECURITY_IDENTIFICATION: the server may identify, but never impersonate, this client.
    const HANDLE h = CreateFileW(name.data(), FILE_READ_DATA | FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES |
        FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (h == INVALID_HANDLE_VALUE) return DialResult::OpenFailed(GetLastError());
    return {PrepareEndpoint(h, file, CheckOwner, SetMessageMode)};
}
} // namespace detail

FrameClient::FrameClient(IFrameResources& resources) noexcept : m_resources(resources) {}
FrameClient::~FrameClient() = default;

ClientResult FrameClient::Connect(std::wstring_view id, std::stop_token stop) noexcept
{
    if (!m_session) m_session.reset(new (std::nothrow) detail::FrameSession(m_resources, detail::OpenTrustedEndpoint));
    return m_session ? m_session->Connect(id, stop) : ClientResult{ClientStatus::SystemError, ERROR_OUTOFMEMORY};
}

ClientResult FrameClient::Poll() noexcept
{
    return m_session ? m_session->Poll() : ClientResult{ClientStatus::InvalidState};
}

void FrameClient::Stop() noexcept
{
    if (m_session) m_session->Stop();
}

ClientDiagnostics FrameClient::Diagnostics() const noexcept
{
    return m_session ? m_session->Diagnostics() : ClientDiagnostics{};
}
} // namespace lumaidd::client

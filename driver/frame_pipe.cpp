// SPDX-License-Identifier: MS-PL
#define NOMINMAX
#include "shared_texture_slots.h"
#include <winternl.h>
#include "frame_pipe.h"
#include "pipe_channel.h"
#include "driver_event_log.h"
#include <cwchar>
#include <intrin.h>
#include <sddl.h>
#include <stop_token>
#include <utility>

namespace lumaidd::driver {
namespace {
using namespace pipe;
constexpr DWORD kHandshakeMs = 5000;
constexpr DWORD kCompletionMs = 10000;
constexpr DWORD kPollMs = 4;
// One client, one outstanding frame, one bounded in-kernel message buffer per
// direction. Interactive clients may read/write but NOT create pipe instances.
constexpr wchar_t kPipeAcl[] =
    L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;UD)(A;;0x120183;;;IU)S:(ML;;NW;;;ME)";

void PipeError(const wchar_t* operation, DWORD error) noexcept
{
    wchar_t text[128]{};
    swprintf_s(text, L"LumaIddDriver: %ls failed (Win32 %lu).\n", operation, error);
    OutputDebugStringW(text);
    events::ReportFramePipeError(operation, error); // Event Log ID 60; enqueue only.
}

struct Session {
    SharedTextureSlots& slots;
    std::string_view instance;
    std::uint64_t generation = 0;
    // A disconnect that invalidates the active generation makes the worker rebuild it (ID 62).
    ~Session()
    {
        if (generation && slots.Disconnect(generation)) events::ReportFramePipeSessionEnded(instance, generation);
    }
};

bool MakeOffer(Session& session, wire::Resources& r) noexcept
{
    auto access = session.slots.AccessResources();
    if (!access.Valid()) return false;
    r.generation = session.generation = access.Generation();
    for (std::uint32_t i = 0; i < r.names.size(); ++i) {
        SharedTextureSlotInfo info;
        if (!access.Slot(i, info) || info.metadata.generation != r.generation || info.metadata.slotIndex != i) return false;
        const auto& m = info.metadata;
        if (!i) {
            r.width = m.width; r.height = m.height; r.format = m.dxgiFormat; r.adapter = m.adapter;
        } else if (r.width != m.width || r.height != m.height || r.format != m.dxgiFormat || r.adapter != m.adapter) {
            return false;
        }
        r.names[i] = info.name;
    }
    return true;
}

bool PeerSession(HANDLE file, DWORD& sessionId) noexcept
{
    // NPFS impersonates the writer of the last message read on this instance
    // (Hello). Identification is sufficient; use the host token for the access
    // check opening the thread token. Do no I/O or logging while impersonating.
    // Elevated clients are accepted; only the session is checked.
    if (!ImpersonateNamedPipeClient(file)) {
        PipeError(L"ImpersonateNamedPipeClient", GetLastError());
        return false;
    }
    HANDLE raw = nullptr;
    DWORD size = 0;
    const bool ok = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw) &&
        GetTokenInformation(raw, TokenSessionId, &sessionId, sizeof(sessionId), &size);
    const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    // Reversion failure is not recoverable: no unwinding, cleanup callback,
    // listener reuse or further application code may run as the peer.
    if (!RevertToSelf()) __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    Handle token(raw);
    if (!ok) PipeError(L"query Pipe peer token", error);
    return ok && sessionId != MAXDWORD;
}

bool QuietAndLive(HANDLE file, HANDLE stop, DWORD sessionId) noexcept
{
    DWORD available = 0;
    return sessionId == WTSGetActiveConsoleSessionId() && WaitForSingleObject(stop, 0) == WAIT_TIMEOUT &&
        PeekNamedPipe(file, nullptr, 0, nullptr, &available, nullptr) && !available;
}

void Serve(HANDLE file, HANDLE stop, SharedTextureSlots& slots, const wire::InstanceId& instance) noexcept
{
    Channel io(file, stop);
    wire::Message msg{};
    if (!io.Valid() || io.Receive(msg, kHandshakeMs) || msg.type != wire::Type::Hello) return;
    DWORD sessionId = MAXDWORD;
    if (!PeerSession(file, sessionId) || msg.instance != instance || sessionId != WTSGetActiveConsoleSessionId()) return;
    // Version negotiation: the highest version both sides implement. Without
    // one, Welcome reports the driver's range and the session ends.
    const std::uint16_t version = wire::SelectVersion(msg.hello.minVersion, msg.hello.maxVersion);
    wire::Message welcome{wire::Type::Welcome};
    welcome.instance = instance;
    welcome.welcome = {version, protocol::kProtocolVersionMin, protocol::kProtocolVersionMax,
        protocol::kDriverCapabilitiesV1};
    if (io.Send(welcome, kHandshakeMs) || version == 0) return;
    while (!slots.Ready()) {
        if (!QuietAndLive(file, stop, sessionId)) return;
        WaitForSingleObject(stop, kPollMs);
    }
    Session session{slots, {instance.text.data(), instance.size}};
    wire::Message offer{wire::Type::Resources, version};
    if (!MakeOffer(session, offer.resources) || sessionId != WTSGetActiveConsoleSessionId() ||
        io.Send(offer, kHandshakeMs) || io.Receive(msg, kHandshakeMs) || msg.version != version ||
        msg.type != wire::Type::Ready || msg.readyGeneration != session.generation) return;
    // Generation and size only; the resource names are never logged (ID 61).
    events::ReportFramePipeClientAttached(session.instance, session.generation, offer.resources.width, offer.resources.height);

    while (QuietAndLive(file, stop, sessionId)) {
        wire::Message publication{wire::Type::Frame, version};
        if (!slots.TryTakePublished(session.generation, publication.frame)) {
            // Ready() alone could be true for an entirely new generation after
            // a mutex contract violation. Never keep polling that pool as G.
            if (slots.AccessResources().Generation() != session.generation) return;
            WaitForSingleObject(stop, kPollMs);
            continue;
        }
        if (io.Send(publication, kCompletionMs) || io.Receive(msg, kCompletionMs) || msg.version != version ||
            msg.type != wire::Type::Complete || !wire::Matches(publication.frame, msg.complete) ||
            !slots.Complete(msg.complete)) return;
    }
}

void Listen(SharedTextureSlots& slots, HANDLE stop, const wire::InstanceId& instance) noexcept
{
    wire::PipeName name;
    if (!wire::MakePipeName(instance, name)) return;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kPipeAcl, SDDL_REVISION_1, &sd, nullptr)) {
        PipeError(L"Frame Pipe security descriptor", GetLastError());
        return;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    bool reported = false;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        Handle file(CreateNamedPipeW(name.data(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, static_cast<DWORD>(wire::kMaxBytes), static_cast<DWORD>(wire::kMaxBytes), 0, &sa));
        if (!file.Get()) {
            if (!reported) PipeError(L"CreateNamedPipe", GetLastError());
            reported = true;
            WaitForSingleObject(stop, 250);
            continue;
        }
        Channel listener(file.Get(), stop);
        while (listener.Valid() && WaitForSingleObject(stop, 0) == WAIT_TIMEOUT && !listener.Connect()) {
            Serve(file.Get(), stop, slots, instance);
            DisconnectNamedPipe(file.Get()); // No FlushFileBuffers: a stalled reader cannot hold shutdown.
        }
        WaitForSingleObject(stop, 50); // Back off if event allocation/connect failed repeatedly.
    }
    LocalFree(sd);
}
} // namespace

bool FramePipe::Start(std::shared_ptr<SharedTextureSlots> slots, HANDLE stop,
                      const protocol::ipc::InstanceId& instance) noexcept
{
    try {
        m_thread = std::jthread([slots = std::move(slots), stop, instance](std::stop_token token) {
            std::stop_callback wake(token, [stop] { SetEvent(stop); });
            Listen(*slots, stop, instance);
        });
        return true;
    } catch (...) { return false; }
}
} // namespace lumaidd::driver

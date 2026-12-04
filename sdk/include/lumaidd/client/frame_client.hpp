// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#pragma once

// C++ client for the Frame Pipe protocol (docs/protocol.md): connects to a
// LumaIddDriver virtual monitor and receives its frames. Windows only.
//
// Usage: create a FrameReceiver, pass it to a FrameClient, Connect once, then
// call Poll on the same thread. After Poll returns Completed (or Idle with a
// previous frame) the receiver's LatestCpuFrame / LatestGpuFrame is valid
// until the next Poll, Stop or destruction.

#include "lumaidd/protocol/pipe_protocol.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string_view>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace lumaidd::client {

using Deadline = std::chrono::steady_clock::time_point;

enum class ResourceFault {
    None, OpenByName, AdapterLuidMismatch, InvalidDescription, DeviceLost, Synchronization, Readback, Other
};
struct ResourceResult {
    ResourceFault fault{};
    std::uint32_t detail{}; // Original HRESULT/Win32 bits (including positive wait statuses).
};

// Resources a FrameClient opens for every offered generation. FrameReceiver
// is the provided implementation; a custom one can be supplied for testing.
class IFrameResources {
public:
    virtual ~IFrameResources() = default;
    // Borrowed arguments, synchronous calls. Honor stop/deadline in every wait.
    // Open succeeds only after validating the offer and opening ALL slots. Every
    // failed OpenSharedResourceByName returns OpenByName plus its original
    // HRESULT; failures at other stages must NOT use OpenByName.
    virtual ResourceResult Open(const protocol::ipc::Resources&, std::stop_token, Deadline) noexcept = 0;
    // Only report success and fill 'completed' after the frame was acquired,
    // copied and released.
    virtual ResourceResult Consume(const protocol::FramePublication&, protocol::FrameCompletion& completed,
                                   std::stop_token, Deadline) noexcept = 0;
    // Called exactly once per Open, including partial failure. Releases every
    // local reference; neither party owns any driver handle. No blocking I/O.
    virtual void Reset() noexcept = 0;
};

enum class ClientStatus {
    Ready,           // A new generation is open (after Connect, or a reconnect inside Poll).
    Idle,            // No new frame yet; normal for a static desktop.
    Completed,       // A new frame was received.
    Stopped,         // Stop was requested.
    InvalidState,    // Call order violated (e.g. Poll before Connect).
    InvalidInstance, // The instance ID is not a valid device instance ID.
    UntrustedOwner,  // The pipe is not owned by LocalService/LocalSystem (not the driver).
    SystemError,     // A Win32 call failed; see win32.
    ProtocolError,   // The peer violated the protocol.
    VersionMismatch, // The driver implements no protocol version this client supports.
    ResourceError,   // Opening or consuming the shared textures failed; see resource.
    Disconnected,    // The driver closed the session.
    Timeout,         // A handshake or frame step exceeded its time budget.
    ReconnectLimit,  // Reconnecting failed too many times; call Connect again.
};
struct ClientResult {
    ClientStatus status{};
    std::uint32_t win32{};
    ResourceResult resource{};
};
struct ClientDiagnostics {
    std::uint32_t reconnects{}, lastDialError{};
    std::uint16_t protocolVersion{};      // Negotiated version of the current session, 0 if none.
    std::uint32_t driverCapabilities{};   // Capability bits from the last Welcome.
    // Only populated when the associated event has occurred; never resource names.
    ClientResult lastDisconnect{ClientStatus::InvalidState};
    ResourceResult lastOpenFailure{};
    std::uint64_t detachedIo{}; // Lifetime total of I/O operations retained past bounded pipe teardown.
};

namespace detail { class FrameSession; }

// Single owner, no background thread or frame queue. The resources must
// outlive the client. Connect, Poll, Stop and Diagnostics are serialized and
// non-reentrant; request_stop() on the caller's stop_source may be called from
// any thread. Connect blocks for at most about 8 seconds. Poll never waits for
// a future frame; after a disconnect it reconnects synchronously (at most 3
// times per Connect) and then returns Ready for the new generation.
class FrameClient final {
public:
    explicit FrameClient(IFrameResources& resources) noexcept;
    ~FrameClient();
    FrameClient(const FrameClient&) = delete;
    FrameClient& operator=(const FrameClient&) = delete;

    // fullInstanceId: the device instance ID, e.g. SWD\LUMAIDDDRIVER\VIRTUALDISPLAY.
    ClientResult Connect(std::wstring_view fullInstanceId, std::stop_token stop) noexcept;
    ClientResult Poll() noexcept;
    void Stop() noexcept; // Idempotent.
    ClientDiagnostics Diagnostics() const noexcept;

private:
    IFrameResources& m_resources;
    std::unique_ptr<detail::FrameSession> m_session;
};

enum class FrameMode {
    Cpu, // Frames are copied to system memory (LatestCpuFrame).
    Gpu, // Frames are copied to a texture on a D3D11 device (LatestGpuFrame).
};

struct FrameReceiverConfig {
    // Expected size; 0 accepts the size the driver offers.
    std::uint32_t width{}, height{};
    // Adapter to open the textures on; all zero uses the adapter the driver
    // renders on. A non-zero LUID must match the driver's render adapter.
    protocol::AdapterLuid adapter{};
    FrameMode mode = FrameMode::Cpu;
    // GPU mode only, optional: the caller's device. It must be created on the
    // render adapter and must not be used concurrently with Poll. Without it the
    // receiver creates its own device (see FrameReceiver::Device).
    ID3D11Device* device{};
};

// A borrowed CPU image in B8G8R8A8_UNORM. Only the first width * 4 bytes of a
// row are pixels; stride includes padding.
struct CpuFrameView {
    std::span<const std::uint8_t> bytes;
    std::size_t stride{};
    std::uint32_t width{}, height{};
    std::uint32_t dxgiFormat{};
};

// A borrowed texture on FrameReceiver::Device(). The receiver keeps the
// reference; AddRef it to use it after the next Poll (its content then changes).
struct GpuFrameView {
    ID3D11Texture2D* texture{};
    std::uint32_t width{}, height{};
    std::uint32_t dxgiFormat{};
};

enum class TextureStep { None, Offer, Device, OpenByName, Description, MutexInterface, Staging,
                         Publication, Acquire, Copy, Map, Release, Readback };
struct TextureFailure {
    TextureStep step{};
    ResourceResult error{};
    std::uint32_t slotIndex{protocol::kSharedTextureSlotCount}; // Slot count means not applicable.
};
struct FrameReceiverDiagnostics {
    std::uint64_t generation{}; // Last offer (also retained on failure/Reset); never a resource name.
    std::uint32_t width{}, height{};
    protocol::AdapterLuid adapter{};
    std::uint64_t openFailures{}, synchronizationFailures{}, readbackFailures{};
    std::uint64_t recoveries{}; // Successful opens following a resource failure.
    TextureFailure lastFailure{}, lastReleaseFailure{};
    // The most recent Consume only: keyed-mutex wait, copy-to-map time and map attempts.
    std::chrono::microseconds lastAcquire{}, lastMapWait{};
    std::uint64_t lastMapPolls{};
};

namespace detail { class TextureBackend; struct FrameReceiverTestAccess; }

// Opens the shared textures of each generation and copies every frame into a
// CPU image or a GPU texture. Supports B8G8R8A8_UNORM frames only. Single
// owner, synchronous and non-reentrant like FrameClient; destroy the client
// before the receiver.
class FrameReceiver final : public IFrameResources {
public:
    explicit FrameReceiver(FrameReceiverConfig config) noexcept;
    ~FrameReceiver() override;
    FrameReceiver(const FrameReceiver&) = delete;
    FrameReceiver& operator=(const FrameReceiver&) = delete;

    ResourceResult Open(const protocol::ipc::Resources&, std::stop_token, Deadline) noexcept override;
    ResourceResult Consume(const protocol::FramePublication&, protocol::FrameCompletion&, std::stop_token,
                           Deadline) noexcept override;
    void Reset() noexcept override;

    // Empty unless the mode matches and a frame was received in this generation.
    CpuFrameView LatestCpuFrame() const noexcept;
    GpuFrameView LatestGpuFrame() const noexcept;
    // The D3D11 device used for the current generation, or null.
    ID3D11Device* Device() const noexcept;
    FrameReceiverDiagnostics Diagnostics() const noexcept { return m_diagnostics; }

private:
    friend struct detail::FrameReceiverTestAccess; // Tests only: injects a fake TextureBackend.
    ResourceResult Fail(TextureStep, ResourceResult, std::uint32_t slot = protocol::kSharedTextureSlotCount) noexcept;
    ResourceResult Abort(ResourceResult) noexcept;
    void UnmapImage() noexcept;
    void Discard() noexcept;

    FrameReceiverConfig m_config;
    CpuFrameView m_cpuView{};   // Non-empty iff the staging texture is still mapped between calls.
    bool m_hasGpuFrame{};
    std::uint32_t m_width{}, m_height{}, m_format{};
    std::unique_ptr<detail::TextureBackend> m_backend;
    FrameReceiverDiagnostics m_diagnostics{};
    std::uint64_t m_generation{}, m_lastFrame{}, m_lastKey{};
    bool m_dirty{}, m_recovering{};
    void* m_pollTimer{}; // High-resolution waitable timer for the map poll.
};

} // namespace lumaidd::client

// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#include "texture_backend.h"

#include <algorithm>
#include <cstdint>
#include <ratio>

namespace lumaidd::client {
namespace {
namespace ipc = protocol::ipc;
using namespace std::chrono_literals;
using protocol::AdapterLuid;
constexpr ResourceResult kDescription{ResourceFault::InvalidDescription, ERROR_INVALID_DATA};
// A comparison failure has no underlying failed COM call.
constexpr ResourceResult kMismatch{ResourceFault::AdapterLuidMismatch, ERROR_INVALID_DATA};
constexpr auto kMaxAcquireWait = 16ms;

ResourceResult Error(ResourceFault fault, HRESULT hr) noexcept
{
    // Only the actual OpenSharedResourceByName error permits FrameClient's disconnect peek.
    if (fault != ResourceFault::OpenByName && (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
        hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)) fault = ResourceFault::DeviceLost;
    return {fault, static_cast<std::uint32_t>(hr)};
}

bool ValidOffer(const ipc::Resources& offer, const FrameReceiverConfig& config) noexcept
{
    // Also validate direct callers. Reuse the codec's canonical generation/three indexed
    // names check rather than parse or reconstruct any part of a name here.
    ipc::Message msg{ipc::Type::Resources};
    msg.version = protocol::kProtocolVersionMax;
    msg.resources = offer;
    ipc::Packet packet;
    return (!config.width || config.width == offer.width) && (!config.height || config.height == offer.height) &&
        offer.format == DXGI_FORMAT_B8G8R8A8_UNORM && ipc::Encode(msg, packet);
}

bool MatchesOffer(const D3D11_TEXTURE2D_DESC& d, const ipc::Resources& r) noexcept
{
    constexpr UINT flags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    return d.Width == r.width && d.Height == r.height && static_cast<UINT>(d.Format) == r.format &&
        d.MipLevels == 1 && d.ArraySize == 1 && d.SampleDesc.Count == 1 && d.SampleDesc.Quality == 0 &&
        // The driver's slots are ordinary DEFAULT textures. In particular never submit
        // a void CopyResource from a restricted/protected texture into a local texture.
        d.Usage == D3D11_USAGE_DEFAULT && !d.CPUAccessFlags && d.MiscFlags == flags;
}

// One bounded ~1 ms high-resolution wait between Map polls. Never longer than the time left
// to the single absolute deadline, and a stop requested before or during the wait is seen by
// the caller's budget.Check() at most one interval later. The wait itself is capped at 10 ms
// even if the timer misbehaves. Returns S_OK or the Win32 failure of the timer calls.
HRESULT WaitMapPoll(HANDLE timer, const detail::TextureBudget& budget, Deadline end) noexcept
{
    using Unit = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>;
    if (budget.stop.stop_requested()) return S_OK;
    const auto left = end - budget.now();
    if (left <= Deadline::duration::zero()) return S_OK;
    const auto wait = std::min<Deadline::duration>(left, 1ms);
    LARGE_INTEGER due{};
    due.QuadPart = -std::chrono::ceil<Unit>(wait).count(); // Relative due time, 100 ns units.
    if (!SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
        return HRESULT_FROM_WIN32(GetLastError());
    const DWORD result = WaitForSingleObject(timer, 10);
    if (result == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}
} // namespace

FrameReceiver::FrameReceiver(FrameReceiverConfig config) noexcept
    : m_config(config), m_backend(detail::MakeTextureBackend()) {}
FrameReceiver::~FrameReceiver()
{
    Reset();
    if (m_pollTimer) CloseHandle(static_cast<HANDLE>(m_pollTimer));
}

void FrameReceiver::UnmapImage() noexcept
{
    if (m_cpuView.bytes.empty()) return;
    m_cpuView = {};
    m_backend->Unmap();
}
void FrameReceiver::Discard() noexcept
{
    m_generation = m_lastFrame = m_lastKey = 0;
    m_width = m_height = m_format = 0;
    m_hasGpuFrame = false;
    UnmapImage();
    if (m_dirty) m_backend->Clear();
    m_dirty = false;
}
void FrameReceiver::Reset() noexcept { Discard(); }

CpuFrameView FrameReceiver::LatestCpuFrame() const noexcept { return m_cpuView; }

GpuFrameView FrameReceiver::LatestGpuFrame() const noexcept
{
    if (!m_hasGpuFrame) return {};
    return {m_backend->Output(), m_width, m_height, m_format};
}

ID3D11Device* FrameReceiver::Device() const noexcept
{
    return m_generation && m_backend ? m_backend->Device() : nullptr;
}

ResourceResult FrameReceiver::Fail(TextureStep step, ResourceResult r, std::uint32_t slot) noexcept
{
    switch (step) {
    case TextureStep::Offer: case TextureStep::Device: case TextureStep::OpenByName:
    case TextureStep::Description: case TextureStep::MutexInterface: case TextureStep::Staging:
        ++m_diagnostics.openFailures; break;
    case TextureStep::Acquire: case TextureStep::Release: ++m_diagnostics.synchronizationFailures; break;
    case TextureStep::Copy: case TextureStep::Map: case TextureStep::Readback: ++m_diagnostics.readbackFailures; break;
    default: break;
    }
    m_diagnostics.lastFailure = {step, r, slot};
    m_recovering = true;
    Discard(); // Transaction rollback, including partial Open; the client's paired Reset is harmless.
    return r;
}

ResourceResult FrameReceiver::Abort(ResourceResult r) noexcept
{
    // A cooperative stop is not a resource failure. Roll back exactly like Fail (generation and
    // keys cleared, staging unmapped, backend cleared) so the next Open starts from a clean state.
    Discard();
    return r;
}

ResourceResult FrameReceiver::Open(const ipc::Resources& r, std::stop_token stop, Deadline end) noexcept
{
    const detail::TextureBudget budget{stop, end};
    const bool cpu = m_config.mode == FrameMode::Cpu;
    m_diagnostics.generation = r.generation;
    m_diagnostics.width = r.width; m_diagnostics.height = r.height; m_diagnostics.adapter = r.adapter;
    HRESULT hr = budget.Check();
    if (hr != S_OK) return Fail(TextureStep::Offer, Error(ResourceFault::Other, hr));
    if (m_dirty) return Fail(TextureStep::Offer, {ResourceFault::Other, ERROR_INVALID_STATE});
    if (!ValidOffer(r, m_config)) return Fail(TextureStep::Offer, kDescription);
    // An all-zero configured LUID accepts the driver's render adapter.
    if (m_config.adapter != AdapterLuid{} && r.adapter != m_config.adapter) return Fail(TextureStep::Offer, kMismatch);
    if (!m_backend) return Fail(TextureStep::Device, Error(ResourceFault::Other, E_OUTOFMEMORY));
    if ((hr = budget.Check()) != S_OK) return Fail(TextureStep::Device, Error(ResourceFault::Other, hr));
    if (cpu && !m_pollTimer) {
        // Once per receiver. No silent fallback to a coarse sleep: the Map poll needs this precision.
        m_pollTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!m_pollTimer) return Fail(TextureStep::Device, Error(ResourceFault::Other, HRESULT_FROM_WIN32(GetLastError())));
    }
    m_dirty = true;
    AdapterLuid actual{};
    // The caller's device (GPU mode only) must live on the render adapter as well.
    hr = m_backend->CreateDevice(r.adapter, cpu ? nullptr : m_config.device, actual, budget);
    if (hr != S_OK) return Fail(TextureStep::Device, Error(ResourceFault::Other, hr));
    if (actual != r.adapter) return Fail(TextureStep::Device, kMismatch);
    D3D11_TEXTURE2D_DESC desc{};
    for (std::uint32_t i = 0; i < r.names.size(); ++i) {
        if ((hr = budget.Check()) != S_OK) return Fail(TextureStep::Offer, Error(ResourceFault::Other, hr), i);
        hr = m_backend->OpenByName(i, r.names[i]);
        if (hr != S_OK) return Fail(TextureStep::OpenByName, Error(ResourceFault::OpenByName, hr), i);
        if ((hr = budget.Check()) == S_OK) hr = m_backend->Describe(i, desc, actual, budget);
        if (hr != S_OK) return Fail(TextureStep::Description, Error(ResourceFault::Other, hr), i);
        if (actual != r.adapter) return Fail(TextureStep::Description, kMismatch, i);
        if (!MatchesOffer(desc, r)) return Fail(TextureStep::Description, kDescription, i);
        if ((hr = budget.Check()) == S_OK) hr = m_backend->QueryMutex(i);
        if (hr != S_OK) return Fail(TextureStep::MutexInterface, Error(ResourceFault::Synchronization, hr), i);
    }
    // The local copy target: CPU staging texture, or a GPU texture the caller can sample or render to.
    desc.MiscFlags = 0;
    if (cpu) {
        desc.BindFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    } else {
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
    }
    if ((hr = budget.Check()) == S_OK) hr = m_backend->CreateOutput(desc);
    if (hr == S_OK) hr = budget.Check();
    if (hr != S_OK) return Fail(TextureStep::Staging, Error(ResourceFault::Readback, hr));
    // Detect removal already observable before commit. An asynchronous loss after
    // this probe is still detected by the first Consume, not by polling during Idle.
    hr = m_backend->DeviceStatus();
    if (hr != S_OK) return Fail(TextureStep::Device, Error(ResourceFault::DeviceLost, hr));
    if ((hr = budget.Check()) != S_OK) return Fail(TextureStep::Staging, Error(ResourceFault::Readback, hr));
    m_width = r.width; m_height = r.height; m_format = r.format;
    m_generation = r.generation;
    if (m_recovering) ++m_diagnostics.recoveries;
    m_recovering = false;
    return {};
}

ResourceResult FrameReceiver::Consume(const protocol::FramePublication& f, protocol::FrameCompletion& completed,
                                      std::stop_token stop, Deadline end) noexcept
{
    const detail::TextureBudget budget{stop, end};
    const bool cpu = m_config.mode == FrameMode::Cpu;
    m_diagnostics.lastAcquire = m_diagnostics.lastMapWait = {};
    m_diagnostics.lastMapPolls = 0;
    // The driver allocates the acquire and release keys of one frame consecutively.
    if (!m_generation || f.generation != m_generation || f.slotIndex >= protocol::kSharedTextureSlotCount ||
        f.frameNumber <= m_lastFrame || f.acquireKey <= m_lastKey ||
        f.releaseKey <= f.acquireKey || f.releaseKey != f.acquireKey + 1)
        return Fail(TextureStep::Publication, kDescription, f.slotIndex);

    UnmapImage(); // The sole local output texture is about to be reused.
    m_hasGpuFrame = false;
    // Every budget check below goes through here, so a stop-token abort is recognised by its
    // origin (Check itself), never by comparing an HRESULT that a D3D call might also return.
    bool aborted = false;
    const auto check = [&]() noexcept {
        const HRESULT r = budget.Check();
        if (r == detail::kBudgetStopped) aborted = true;
        return r;
    };
    HRESULT hr = check();
    if (hr == S_OK) {
        // Floor to whole milliseconds (sub-ms => zero wait), never INFINITE. A single
        // failed acquisition terminates the session; do not release an unowned mutex.
        const auto ms = std::clamp(std::chrono::duration_cast<std::chrono::milliseconds>(end - budget.now()),
                                   0ms, kMaxAcquireWait);
        const auto acquireStart = budget.now();
        hr = m_backend->Acquire(f.slotIndex, f.acquireKey, static_cast<DWORD>(ms.count()));
        m_diagnostics.lastAcquire = std::chrono::duration_cast<std::chrono::microseconds>(budget.now() - acquireStart);
    }
    if (hr != S_OK) {
        const auto error = Error(ResourceFault::Synchronization, hr);
        return aborted ? Abort(error) : Fail(TextureStep::Acquire, error, f.slotIndex);
    }

    // Exactly one unlock on every path from successful acquire, including stop, expiry,
    // abandoned device or a failed copy. Never publish a completion for cleanup alone.
    auto fault = ResourceFault::Readback;
    const auto checkDevice = [&]() noexcept {
        const HRESULT reason = m_backend->DeviceStatus();
        if (reason != S_OK) fault = ResourceFault::DeviceLost;
        return reason;
    };
    TextureStep step = TextureStep::Copy;
    const auto copyStart = budget.now();
    bool copySubmitted = false;
    // CPU mode flushes so the copy starts before the Map poll. In GPU mode ReleaseSync
    // orders the copy before the driver's next acquire.
    if ((hr = check()) == S_OK) { copySubmitted = true; hr = m_backend->Copy(f.slotIndex, cpu); }
    bool mapped = false;
    D3D11_MAPPED_SUBRESOURCE view{};
    if (cpu) {
        if (hr == S_OK) hr = checkDevice();
        if (hr == S_OK) {
            step = TextureStep::Map;
            hr = check();
            while (hr == S_OK) {
                ++m_diagnostics.lastMapPolls;
                hr = m_backend->TryMap(view);
                if (hr == S_OK) { mapped = true; break; }
                if (hr != DXGI_ERROR_WAS_STILL_DRAWING) break;
                // Keep the original busy HRESULT if polling expires. No blocking Map,
                // no restart of the single absolute publication/Complete deadline.
                const HRESULT waited = WaitMapPoll(static_cast<HANDLE>(m_pollTimer), budget, end);
                if (waited != S_OK) { hr = waited; break; }
                const HRESULT remaining = check();
                if (remaining == static_cast<HRESULT>(WAIT_TIMEOUT)) break;
                hr = remaining;
            }
        }
        if (copySubmitted)
            m_diagnostics.lastMapWait = std::chrono::duration_cast<std::chrono::microseconds>(budget.now() - copyStart);
    }
    // CPU mode: a successful Map witnesses that the full GPU copy has finished while locked.
    // From this point on CPU reads touch only our own staging resource.
    const HRESULT unlock = m_backend->Release(f.slotIndex, f.releaseKey);
    if (unlock != S_OK) {
        m_diagnostics.lastReleaseFailure = {TextureStep::Release, Error(ResourceFault::Synchronization, unlock), f.slotIndex};
        if (hr == S_OK) { hr = unlock; step = TextureStep::Release; fault = ResourceFault::Synchronization; }
        else ++m_diagnostics.synchronizationFailures;
    }
    const auto rowBytes = std::size_t{4} * m_width;
    if (hr == S_OK) {
        if (cpu) {
            step = TextureStep::Readback;
            if (!view.pData || view.RowPitch < rowBytes) hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        if (hr == S_OK) hr = check();
        if (hr == S_OK) hr = checkDevice();
        if (hr == S_OK) hr = check();
    }
    if (hr != S_OK) {
        if (mapped) m_backend->Unmap();
        const auto error = Error(fault, hr);
        // Stop abort: hr is exactly the Check() result (nothing assigns hr after a failed check).
        return aborted ? Abort(error) : Fail(step, error, f.slotIndex);
    }
    if (cpu) {
        // Map(READ) returned the whole CPU-accessible subresource, not just a readiness
        // fence or sample texel. Keep that one local map as the latest image across Idle
        // polls so the caller can read it directly, without a second full-frame cache.
        // A 16384-row image times any UINT pitch fits size_t on 64-bit targets.
        const auto extent = std::size_t{m_height - 1} * view.RowPitch + rowBytes;
        m_cpuView = {std::span(static_cast<const std::uint8_t*>(view.pData), extent), view.RowPitch,
                     m_width, m_height, m_format};
    } else {
        m_hasGpuFrame = true;
    }
    completed = {m_generation, f.frameNumber, f.slotIndex};
    m_lastFrame = f.frameNumber;
    m_lastKey = f.releaseKey;
    return {};
}
} // namespace lumaidd::client

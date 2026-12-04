// SPDX-License-Identifier: MS-PL
#define NOMINMAX
#include "shared_texture_slots.h"

#include <winternl.h>
#include <bcrypt.h>
#include <sddl.h>
#include <limits>
#include <new>
#include <utility>

namespace lumaidd::driver {
namespace {

using lumaidd::protocol::AdapterLuid;

std::atomic<std::uint64_t> g_nextGeneration{1};

// Generations are never recycled during this driver process lifetime. Exhaustion
// fails resource creation explicitly instead of allowing an old-client ABA.
std::uint64_t AllocateGeneration() noexcept
{
    std::uint64_t next = g_nextGeneration.load(std::memory_order_relaxed);
    constexpr auto kLastReserved = std::numeric_limits<std::uint64_t>::max();
    while (next != 0 && next != kLastReserved) {
        if (g_nextGeneration.compare_exchange_weak(next, next + 1,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
            return next;
        }
    }
    return 0;
}

HRESULT NonSuccessKeyResult(HRESULT result) noexcept
{
    // Some sync failures can be plain Win32 status values rather than FAILED
    // HRESULTs. Never let one masquerade as S_FALSE (an intentional frame skip).
    return FAILED(result) ? result : E_FAIL;
}

} // namespace

SharedTextureSlots::GpuSlot::GpuSlot(GpuSlot&& other) noexcept
    : texture(std::move(other.texture)), keyedMutex(std::move(other.keyedMutex)),
      sharedHandle(std::exchange(other.sharedHandle, nullptr)), name(other.name), metadata(other.metadata)
{
    other.metadata = {};
}

SharedTextureSlots::GpuSlot& SharedTextureSlots::GpuSlot::operator=(GpuSlot&& other) noexcept
{
    if (this != &other) {
        Reset();
        texture = std::move(other.texture);
        keyedMutex = std::move(other.keyedMutex);
        sharedHandle = std::exchange(other.sharedHandle, nullptr);
        name = other.name;
        metadata = other.metadata;
        other.metadata = {};
    }
    return *this;
}

SharedTextureSlots::GpuSlot::~GpuSlot()
{
    Reset();
}

void SharedTextureSlots::GpuSlot::Reset() noexcept
{
    if (sharedHandle) {
        CloseHandle(sharedHandle);
        sharedHandle = nullptr;
    }
    keyedMutex.Reset();
    texture.Reset();
    metadata = {};
}

SharedTextureSlots::ResourceAccess::ResourceAccess(
    std::shared_ptr<SharedTextureSlots> owner) noexcept
    : m_owner(std::move(owner)), m_lock(m_owner->m_resourceMutex),
      m_valid(m_owner->m_resourceActive.load(std::memory_order_acquire))
{
}

SharedTextureSlots::ResourceAccess::ResourceAccess(ResourceAccess&& other) noexcept
    : m_owner(std::move(other.m_owner)), m_lock(std::move(other.m_lock)),
      m_valid(other.m_valid)
{
    other.m_valid = false;
}

std::uint64_t SharedTextureSlots::ResourceAccess::Generation() const noexcept
{
    return m_valid ? m_owner->m_resourceGeneration : 0;
}

bool SharedTextureSlots::ResourceAccess::Slot(
    std::uint32_t slotIndex, SharedTextureSlotInfo& info) const noexcept
{
    info = {};
    if (!m_valid || slotIndex >= kSlotCount) {
        return false;
    }
    const GpuSlot& slot = m_owner->m_gpuSlots[slotIndex];
    info.metadata = slot.metadata;
    info.name = slot.name;
    return slot.sharedHandle != nullptr;
}

std::shared_ptr<SharedTextureSlots> SharedTextureSlots::Create(LUID renderAdapter) noexcept
{
    try {
        auto* slots = new (std::nothrow) SharedTextureSlots(renderAdapter);
        if (!slots) {
            return nullptr;
        }
        std::shared_ptr<SharedTextureSlots> owner(slots);
        owner->m_resourceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!owner->m_resourceEvent) {
            return nullptr;
        }
        return owner;
    } catch (...) {
        return nullptr;
    }
}

SharedTextureSlots::SharedTextureSlots(LUID renderAdapter) noexcept
    : m_renderAdapter(AdapterLuid{renderAdapter.LowPart, renderAdapter.HighPart})
{
}

SharedTextureSlots::~SharedTextureSlots()
{
    Invalidate();
    if (m_resourceEvent) {
        CloseHandle(m_resourceEvent);
        m_resourceEvent = nullptr;
    }
}

SharedTextureSlots::ResourceAccess SharedTextureSlots::AccessResources() noexcept
{
    auto owner = weak_from_this().lock();
    return owner ? ResourceAccess(std::move(owner)) : ResourceAccess{};
}

HRESULT SharedTextureSlots::CreateSlots(ID3D11Device* device,
    const D3D11_TEXTURE2D_DESC& source, std::array<GpuSlot, kSlotCount>& slots,
    std::uint64_t generation) noexcept
{
    protocol::ipc::GenerationRandom random{};
    const NTSTATUS status = BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) return HRESULT_FROM_NT(status);

    // MS Learn: IDXGIResource1::CreateSharedHandle, DXGI shared resource access
    // constants, and ID3D11Device1::OpenSharedResourceByName. READ is 0x80000000
    // (GR), WRITE is 1. The producer (SY or the LocalService UMDF host, including
    // its restricted UD SID) needs read/write. IU only opens a read/copy source;
    // IDXGIKeyedMutex synchronizes that interface, not a separate waitable NT
    // handle. No WRITE, SYNCHRONIZE, generic-all or DACL rights are needed by IU.
    static_assert(DXGI_SHARED_RESOURCE_READ == 0x80000000u && DXGI_SHARED_RESOURCE_WRITE == 1);
    constexpr wchar_t acl[] = L"D:P(A;;0x80000001;;;SY)(A;;0x80000001;;;LS)(A;;0x80000001;;;UD)(A;;GR;;;IU)";
    struct Descriptor {
        PSECURITY_DESCRIPTOR value{};
        ~Descriptor() { if (value) LocalFree(value); }
    } descriptor;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl, SDDL_REVISION_1, &descriptor.value, nullptr))
        return HRESULT_FROM_WIN32(GetLastError());
    SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor.value, FALSE};
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        D3D11_TEXTURE2D_DESC description{};
        description.Width = source.Width;
        description.Height = source.Height;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = source.Format;
        description.SampleDesc.Count = 1;
        description.SampleDesc.Quality = 0;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        description.CPUAccessFlags = 0;
        description.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                                D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        GpuSlot& slot = slots[i];
        HRESULT hr = device->CreateTexture2D(&description, nullptr, slot.texture.GetAddressOf());
        if (FAILED(hr)) {
            return hr;
        }
        Microsoft::WRL::ComPtr<IDXGIResource1> resource;
        hr = slot.texture.As(&resource);
        if (FAILED(hr)) {
            return hr;
        }
        slot.name = protocol::ipc::MakeResourceName(generation, random, static_cast<std::uint32_t>(i));
        const auto wideName = protocol::ipc::WideResourceName(slot.name);
        hr = resource->CreateSharedHandle(&sa, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
            wideName.data(), &slot.sharedHandle);
        if (FAILED(hr)) {
            return hr;
        }
        hr = slot.texture.As(&slot.keyedMutex);
        if (FAILED(hr)) {
            return hr;
        }

        slot.metadata.slotIndex = static_cast<std::uint32_t>(i);
        slot.metadata.width = source.Width;
        slot.metadata.height = source.Height;
        slot.metadata.dxgiFormat = static_cast<std::uint32_t>(source.Format);
        slot.metadata.adapter = m_renderAdapter;
        slot.metadata.generation = generation;
    }
    return S_OK;
}

HRESULT SharedTextureSlots::Rebuild(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& source,
                                    RebuildSnapshot* snapshot) noexcept
{
    if (!device || m_shutdown.load(std::memory_order_acquire)) {
        return S_FALSE;
    }
    if (source.Width == 0 || source.Height == 0 || source.Format == DXGI_FORMAT_UNKNOWN ||
        source.MipLevels != 1 || source.ArraySize != 1 ||
        source.SampleDesc.Count != 1 || source.SampleDesc.Quality != 0) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    m_resourceActive.store(false, std::memory_order_release);
    m_tracker.Invalidate();
    std::uint64_t changeSerial = 0;
    {
        std::lock_guard resourceLock(m_resourceMutex);
        ClearResourcesLocked();
        changeSerial = m_changeSerialAtomic.load(std::memory_order_acquire);
        // Any disconnect after this point changes the serial and re-arms the
        // request, so creation cannot accidentally consume a newer request.
        m_maintenanceRequested.store(false, std::memory_order_release);
    }

    const std::uint64_t generation = AllocateGeneration();
    if (generation == 0) {
        return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
    }
    std::array<GpuSlot, kSlotCount> created;
    const HRESULT createdResult = CreateSlots(device, source, created, generation);
    if (FAILED(createdResult)) {
        m_generationFailure = createdResult; // Worker reports after releasing/completing any IddCx frame.
        return createdResult; // Local destructors close every partial handle/resource.
    }

    std::lock_guard resourceLock(m_resourceMutex);
    if (m_shutdown.load(std::memory_order_acquire) ||
        changeSerial != m_changeSerialAtomic.load(std::memory_order_acquire)) {
        return S_FALSE; // A disconnect/stop raced creation; do not expose stale work.
    }
    const HRESULT deviceRemoved = device->GetDeviceRemovedReason();
    if (deviceRemoved != S_OK) {
        return deviceRemoved; // Keep the removed device's resources unexposed.
    }
    if (!m_tracker.BeginGeneration(generation)) {
        return E_FAIL;
    }
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        m_gpuSlots[i] = std::move(created[i]);
    }
    m_resourceGeneration = generation;
    m_nextFrameNumber = 1;
    m_sourceDescription = source;
    m_hasSourceDescription = true;
    m_resourceActive.store(true, std::memory_order_release);
    if (snapshot) {
        *snapshot = {generation, source.Width, source.Height};
    }
    return S_OK;
}

bool SharedTextureSlots::NextSyncKeys(std::uint64_t& acquireKey,
                                      std::uint64_t& releaseKey) noexcept
{
    constexpr auto kMaximum = std::numeric_limits<std::uint64_t>::max();
    if (m_nextSyncKey == 0 || m_nextSyncKey > kMaximum - 2) {
        return false;
    }
    acquireKey = m_nextSyncKey++;
    releaseKey = m_nextSyncKey++;
    return true;
}

HRESULT SharedTextureSlots::Maintain(ID3D11Device* device, ID3D11DeviceContext* context,
                                     RebuildSnapshot& snapshot) noexcept
{
    if (!device || !context) {
        return E_INVALIDARG;
    }
    if (!m_maintenanceRequested.load(std::memory_order_acquire)) {
        return S_FALSE;
    }
    std::lock_guard gpuLock(m_gpuMutex);
    if (m_shutdown.load(std::memory_order_acquire) ||
        !m_maintenanceRequested.load(std::memory_order_acquire)) {
        return S_FALSE;
    }
    if (!m_hasSourceDescription) {
        // A pool with no validated first surface still waits for that surface.
        return S_FALSE;
    }
    snapshot = {};
    const HRESULT rebuilt = Rebuild(device, m_sourceDescription, &snapshot);
    if (rebuilt != S_OK) {
        return rebuilt;
    }
    // A static desktop delivers no new surface after a disconnect, so the new
    // generation's first frame is this chain's last publication, if any.
    return PublishCachedFrame(device, context);
}

HRESULT SharedTextureSlots::CopyFrame(ID3D11Device* device, ID3D11DeviceContext* context,
                                      ID3D11Texture2D* acquiredTexture) noexcept
{
    // Also makes public Invalidate safe if shutdown is requested from elsewhere.
    std::lock_guard gpuLock(m_gpuMutex);
    if (!device || !context || !acquiredTexture) {
        return E_INVALIDARG;
    }
    D3D11_TEXTURE2D_DESC source{};
    acquiredTexture->GetDesc(&source);
    if (!m_resourceActive.load(std::memory_order_acquire) || !m_tracker.Active()) {
        if (m_shutdown.load(std::memory_order_acquire)) {
            return S_FALSE;
        }
        const D3D11_TEXTURE2D_DESC& rebuildSource =
            m_hasSourceDescription ? m_sourceDescription : source;
        const HRESULT rebuilt = Rebuild(device, rebuildSource);
        if (rebuilt != S_OK) {
            return rebuilt;
        }
        // The metadata check below independently rejects a current surface that
        // is incompatible with the cached description used to restore the pool.
        // This fresh surface, not the cached frame, starts the new generation.
    }
    return PublishCopy(device, context, acquiredTexture, source, true);
}

HRESULT SharedTextureSlots::PublishCachedFrame(ID3D11Device* device,
                                               ID3D11DeviceContext* context) noexcept
{
    if (!m_cachedFrameValid) {
        return S_OK; // Nothing published on this chain yet: the generation starts empty.
    }
    if (!CachedFrameMatches(device, m_sourceDescription)) {
        // Mode/orientation change or another device: discard, never publish.
        ReleaseCachedFrame();
        return S_OK;
    }
    D3D11_TEXTURE2D_DESC cached{};
    m_cachedFrame->GetDesc(&cached);
    const HRESULT published = PublishCopy(device, context, m_cachedFrame.Get(), cached, false);
    if (published == S_OK) {
        return S_OK;
    }
    // Keep the cache only while it can actually start generations. Dropping it
    // on a skip bounds a keyed-mutex contract Disconnect to one more (empty)
    // rebuild, instead of rebuilding and republishing in a loop.
    ReleaseCachedFrame();
    if (published == S_FALSE || published == DXGI_ERROR_UNSUPPORTED) {
        return S_OK; // Not a chain failure; a newer Disconnect re-arms Maintain.
    }
    return published; // Device and keyed-mutex errors are classified as in CopyFrame.
}

bool SharedTextureSlots::CachedFrameMatches(ID3D11Device* device,
                                            const D3D11_TEXTURE2D_DESC& source) const noexcept
{
    if (!m_cachedFrame) {
        return false;
    }
    // Ask the texture for its own device rather than remembering a pointer: the
    // cache is never copied across devices (or, with them, adapters).
    Microsoft::WRL::ComPtr<ID3D11Device> owner;
    m_cachedFrame->GetDevice(owner.GetAddressOf());
    D3D11_TEXTURE2D_DESC cached{};
    m_cachedFrame->GetDesc(&cached);
    return owner.Get() == device && cached.Width == source.Width &&
           cached.Height == source.Height && cached.Format == source.Format;
}

bool SharedTextureSlots::PrepareCachedFrame(ID3D11Device* device,
                                            const D3D11_TEXTURE2D_DESC& source) noexcept
{
    if (CachedFrameMatches(device, source)) {
        return true;
    }
    ReleaseCachedFrame();
    if (FAILED(m_cacheFailure)) {
        return false; // Never retry a failed allocation on every frame of this chain.
    }
    D3D11_TEXTURE2D_DESC description{};
    description.Width = source.Width;
    description.Height = source.Height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = source.Format;
    description.SampleDesc.Count = 1;
    description.SampleDesc.Quality = 0;
    description.Usage = D3D11_USAGE_DEFAULT;
    // Same layout as a slot, so both directions are plain same-format copies.
    description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    description.CPUAccessFlags = 0;
    description.MiscFlags = 0; // Driver-private: no shared handle, name or keyed mutex.
    const HRESULT hr = device->CreateTexture2D(&description, nullptr, m_cachedFrame.GetAddressOf());
    if (FAILED(hr)) {
        m_cachedFrame.Reset();
        m_cacheFailure = hr; // Worker reports after chain retirement, never here.
        return false;
    }
    return true;
}

void SharedTextureSlots::ReleaseCachedFrame() noexcept
{
    m_cachedFrameValid = false;
    m_cachedFrame.Reset();
}

HRESULT SharedTextureSlots::PublishCopy(ID3D11Device* device, ID3D11DeviceContext* context,
                                        ID3D11Texture2D* sourceTexture,
                                        const D3D11_TEXTURE2D_DESC& source,
                                        bool updateCache) noexcept
{
    if (m_nextFrameNumber == 0) {
        return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
    }
    const std::uint64_t frameNumber = m_nextFrameNumber++;

    FrameReservation reservation;
    const ReserveFrameResult reserved = m_tracker.TryReserve(reservation);
    if (reserved == ReserveFrameResult::NoFreeSlot) {
        return S_FALSE;
    }
    if (reserved != ReserveFrameResult::Reserved) {
        return S_FALSE; // Disconnect/stop won the race; the next frame can rebuild.
    }

    const auto& metadata = m_gpuSlots[reservation.slotIndex].metadata;
    if (source.Width != metadata.width || source.Height != metadata.height ||
        source.Format != static_cast<DXGI_FORMAT>(metadata.dxgiFormat) ||
        source.MipLevels != 1 || source.ArraySize != 1 ||
        source.SampleDesc.Count != 1 || source.SampleDesc.Quality != 0) {
        m_tracker.Abort(reservation);
        return DXGI_ERROR_UNSUPPORTED;
    }

    FramePublication publication{};
    publication.generation = reservation.generation;
    publication.frameNumber = frameNumber;
    publication.slotIndex = reservation.slotIndex;
    if (!NextSyncKeys(publication.acquireKey, publication.releaseKey)) {
        m_tracker.Abort(reservation);
        return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
    }
    // Allocate before taking the keyed mutex. A cache that cannot be created
    // only disables first-frame reuse; this frame is still published.
    const bool cacheThisFrame = updateCache && PrepareCachedFrame(device, source);

    GpuSlot& slot = m_gpuSlots[reservation.slotIndex];
    // A free slot should have no reader. A zero timeout enforces that contract
    // without letting a faulty client block Windows desktop rendering.
    HRESULT hr = slot.keyedMutex->AcquireSync(reservation.producerKey, 0);
    if (hr != S_OK) {
        m_tracker.Abort(reservation);
        const HRESULT removed = device->GetDeviceRemovedReason();
        if (removed != S_OK) return NonSuccessKeyResult(removed);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
            hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) return hr;
        // Complete only declared ownership returned. WAIT_TIMEOUT (or an
        // abandoned/invalid mutex on this still-live device) means this pool is
        // unsafe, not that the IddCx chain failed. Never copy into this slot.
        Disconnect(reservation.generation);
        return S_FALSE;
    }
    context->CopyResource(slot.texture.Get(), sourceTexture);
    if (cacheThisFrame) {
        // GPU-only copy of exactly the slot's pixels, queued on the same
        // immediate context and submitted by ReleaseSync with the slot copy.
        // Until Publish succeeds the cache does not hold a published frame.
        m_cachedFrameValid = false;
        context->CopyResource(m_cachedFrame.Get(), slot.texture.Get());
    }
    hr = slot.keyedMutex->ReleaseSync(publication.acquireKey);
    if (hr != S_OK) {
        return NonSuccessKeyResult(hr);
    }
    hr = device->GetDeviceRemovedReason();
    if (hr != S_OK) {
        return NonSuccessKeyResult(hr);
    }
    if (!m_tracker.Publish(reservation, publication)) {
        return m_resourceActive.load(std::memory_order_acquire) ? E_FAIL : S_FALSE;
    }
    if (cacheThisFrame) {
        m_cachedFrameValid = true;
    }
    return S_OK;
}

bool SharedTextureSlots::TryTakePublished(std::uint64_t expectedGeneration,
                                          FramePublication& publication) noexcept
{
    publication = {};
    if (!m_resourceActive.load(std::memory_order_acquire)) {
        return false;
    }
    return m_tracker.TryTakePublished(expectedGeneration, publication);
}

bool SharedTextureSlots::Complete(const FrameCompletion& completion) noexcept
{
    if (!m_resourceActive.load(std::memory_order_acquire)) {
        return false;
    }
    return m_tracker.Complete(completion);
}

bool SharedTextureSlots::Disconnect(std::uint64_t expectedGeneration) noexcept
{
    std::lock_guard resourceLock(m_resourceMutex);
    if (m_shutdown.load(std::memory_order_acquire) ||
        !m_resourceActive.load(std::memory_order_acquire) || expectedGeneration == 0 ||
        expectedGeneration != m_resourceGeneration) {
        return false;
    }
    m_resourceActive.store(false, std::memory_order_release);
    m_changeSerialAtomic.fetch_add(1, std::memory_order_acq_rel);
    m_maintenanceRequested.store(true, std::memory_order_release);
    m_tracker.InvalidateGeneration(expectedGeneration);
    // The worker rebuilds from its cached validated description; no Pipe I/O or
    // D3D destruction occurs on this IPC thread.
    SetEvent(m_resourceEvent);
    return true;
}

void SharedTextureSlots::StopPublishing() noexcept
{
    std::lock_guard resourceLock(m_resourceMutex);
    m_shutdown.store(true, std::memory_order_release);
    m_resourceActive.store(false, std::memory_order_release);
    m_changeSerialAtomic.fetch_add(1, std::memory_order_acq_rel);
    m_tracker.Invalidate();
}

void SharedTextureSlots::Invalidate() noexcept
{
    StopPublishing();
    // Wait at most for the worker's bounded D3D copy section, never for a Pipe.
    std::lock_guard gpuLock(m_gpuMutex);
    std::lock_guard resourceLock(m_resourceMutex);
    ClearResourcesLocked();
    // Unassign, device loss and stop invalidate every generation; the cached
    // frame belongs to this chain's device and never outlives that.
    ReleaseCachedFrame();
}

void SharedTextureSlots::ClearResourcesLocked() noexcept
{
    for (auto& slot : m_gpuSlots) {
        slot.Reset();
    }
}

} // namespace lumaidd::driver

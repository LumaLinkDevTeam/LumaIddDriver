// SPDX-License-Identifier: MS-PL
#pragma once

#include "frame_slot_tracker.h"
#include "lumaidd/protocol/pipe_protocol.h"

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <d3d11_2.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

namespace lumaidd::driver {

struct SharedTextureSlotInfo {
    lumaidd::protocol::SharedTextureSlotMetadata metadata{};
    protocol::ipc::ResourceName name{};
};

// Diagnostic snapshot of a committed maintenance rebuild; no GPU resources or names.
struct RebuildSnapshot {
    std::uint64_t generation = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// Owns one generation of fixed D3D11 shared textures. Only the SwapChain worker
// calls CopyFrame/Maintain and performs GPU work, including the driver-private
// copy of the last published frame. Publication, completion, disconnect and
// resource inspection are safe to call from the Frame Pipe threads.
class SharedTextureSlots : public std::enable_shared_from_this<SharedTextureSlots> {
public:
    // Snapshot names and metadata consistently from a single active generation.
    // Do not perform Pipe I/O or wait for a client while holding this guard.
    class ResourceAccess {
    public:
        ResourceAccess() noexcept = default;
        ResourceAccess(const ResourceAccess&) = delete;
        ResourceAccess& operator=(const ResourceAccess&) = delete;
        ResourceAccess(ResourceAccess&& other) noexcept;
        ResourceAccess& operator=(ResourceAccess&&) = delete;
        ~ResourceAccess() = default;

        bool Valid() const noexcept { return m_valid; }
        std::uint64_t Generation() const noexcept;
        bool Slot(std::uint32_t slotIndex, SharedTextureSlotInfo& info) const noexcept;

    private:
        friend class SharedTextureSlots;
        explicit ResourceAccess(std::shared_ptr<SharedTextureSlots> owner) noexcept;

        std::shared_ptr<SharedTextureSlots> m_owner;
        std::unique_lock<std::mutex> m_lock;
        bool m_valid = false;
    };

    static std::shared_ptr<SharedTextureSlots> Create(LUID renderAdapter) noexcept;
    ~SharedTextureSlots();

    SharedTextureSlots(const SharedTextureSlots&) = delete;
    SharedTextureSlots& operator=(const SharedTextureSlots&) = delete;

    // S_OK means copied and published, S_FALSE means deliberately skipped.
    // Any other result fails the SwapChain so IddCx can provide a replacement.
    HRESULT CopyFrame(ID3D11Device* device, ID3D11DeviceContext* context,
                      ID3D11Texture2D* acquiredTexture) noexcept;

    // Worker-only maintenance rebuilds after a disconnect even when the static
    // desktop produces no new acquired surface. If this chain has published a
    // frame of the same size/format, that cached frame becomes frame 1 of the
    // new generation through the CopyFrame path. S_FALSE means no work was due.
    // Only read snapshot on S_OK: it describes the commit, not the pool's later state.
    HRESULT Maintain(ID3D11Device* device, ID3D11DeviceContext* context, RebuildSnapshot& snapshot) noexcept;
    HRESULT GenerationFailure() const noexcept { return m_generationFailure; } // Worker-only exit diagnostic.
    // Worker-only exit diagnostic: the cache could not be created, so this chain
    // published normally but started rebuilt generations empty.
    HRESULT CachedFrameFailure() const noexcept { return m_cacheFailure; }

    // Non-blocking latest-frame handoff and completion validation for the Frame Pipe.
    // The negotiated generation is checked before any pending state changes.
    bool TryTakePublished(std::uint64_t expectedGeneration,
                          FramePublication& publication) noexcept;
    bool Complete(const FrameCompletion& completion) noexcept;

    // A matching active disconnect invalidates this generation immediately and
    // wakes the SwapChain worker to reclaim/recreate resources. A duplicate
    // disconnect for an already inactive generation has no side effects.
    bool Disconnect(std::uint64_t expectedGeneration) noexcept;

    ResourceAccess AccessResources() noexcept;
    bool Ready() const noexcept { return m_resourceActive.load(std::memory_order_acquire); }
    // Borrowed auto-reset event, owned by this pool and valid for its lifetime.
    HANDLE MaintenanceEvent() const noexcept { return m_resourceEvent; }

    // RequestStop uses this to prevent any further publication without touching
    // D3D objects concurrently. Invalidate is idempotent and releases handles.
    void StopPublishing() noexcept;
    void Invalidate() noexcept;

private:
    struct GpuSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex;
        HANDLE sharedHandle = nullptr;
        protocol::ipc::ResourceName name{};
        lumaidd::protocol::SharedTextureSlotMetadata metadata{};

        GpuSlot() = default;
        GpuSlot(const GpuSlot&) = delete;
        GpuSlot& operator=(const GpuSlot&) = delete;
        GpuSlot(GpuSlot&& other) noexcept;
        GpuSlot& operator=(GpuSlot&& other) noexcept;
        ~GpuSlot();
        void Reset() noexcept;
    };

    explicit SharedTextureSlots(LUID renderAdapter) noexcept;

    HRESULT Rebuild(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& source,
                    RebuildSnapshot* snapshot = nullptr) noexcept;
    HRESULT CreateSlots(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& source,
                        std::array<GpuSlot, lumaidd::protocol::kSharedTextureSlotCount>& slots,
                        std::uint64_t generation) noexcept;
    bool NextSyncKeys(std::uint64_t& acquireKey, std::uint64_t& releaseKey) noexcept;
    void ClearResourcesLocked() noexcept;

    // The single slot-selection, keyed-mutex, frame-number and publication path
    // for both IddCx surfaces and the cached frame. Caller holds m_gpuMutex.
    HRESULT PublishCopy(ID3D11Device* device, ID3D11DeviceContext* context,
                        ID3D11Texture2D* sourceTexture, const D3D11_TEXTURE2D_DESC& source,
                        bool updateCache) noexcept;
    HRESULT PublishCachedFrame(ID3D11Device* device, ID3D11DeviceContext* context) noexcept;
    bool CachedFrameMatches(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& source) const noexcept;
    bool PrepareCachedFrame(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& source) noexcept;
    void ReleaseCachedFrame() noexcept;

    static constexpr std::size_t kSlotCount = lumaidd::protocol::kSharedTextureSlotCount;

    const lumaidd::protocol::AdapterLuid m_renderAdapter;
    FrameSlotTracker m_tracker;

    // Serializes D3D creation/copy with final destruction. Normally only the
    // SwapChain worker acquires it; shutdown may wait for one bounded copy.
    std::mutex m_gpuMutex;

    // Protects handle/texture destruction against ResourceAccess. The worker
    // does not hold this mutex around CopyResource or keyed-mutex operations.
    std::mutex m_resourceMutex;
    std::array<GpuSlot, kSlotCount> m_gpuSlots;
    std::uint64_t m_resourceGeneration = 0; // Last generation, also while inactive.
    HANDLE m_resourceEvent = nullptr;
    std::atomic<std::uint64_t> m_changeSerialAtomic{0};
    std::atomic<bool> m_maintenanceRequested{false};
    std::atomic<bool> m_resourceActive{false};
    std::atomic<bool> m_shutdown{false};

    // SwapChain-worker-only description and counters. The description is cached
    // only after validation, so maintenance never retains an IddCx surface.
    HRESULT m_generationFailure = S_OK;
    D3D11_TEXTURE2D_DESC m_sourceDescription{};
    bool m_hasSourceDescription = false;
    // A new resource generation restarts frame numbering but never reuses a
    // keyed-mutex key within this pool instance.
    std::uint64_t m_nextFrameNumber = 1;
    std::uint64_t m_nextSyncKey = 1;

    // Guarded by m_gpuMutex. A plain (non-shared, no keyed mutex) texture on this
    // chain's device holding the last successfully published frame. It survives
    // per-generation rebuilds and is released only by Invalidate.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cachedFrame;
    bool m_cachedFrameValid = false;
    HRESULT m_cacheFailure = S_OK; // First allocation failure; disables the cache for this pool.
};

} // namespace lumaidd::driver

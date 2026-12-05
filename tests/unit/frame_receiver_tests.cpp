// SPDX-License-Identifier: MS-PL
#include "texture_backend.h"
#include "test_assert.h"
#include "test_env.h"

#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace lumaidd::client::detail {
struct FrameReceiverTestAccess {
    static void Inject(FrameReceiver& receiver, std::unique_ptr<TextureBackend> backend) noexcept
    {
        receiver.m_backend = std::move(backend);
    }
};
} // namespace lumaidd::client::detail

namespace {
using namespace lumaidd::client;
using namespace std::chrono_literals;
namespace ipc = lumaidd::protocol::ipc;
using lumaidd::protocol::AdapterLuid;
using lumaidd::protocol::FrameCompletion;
using lumaidd::protocol::FramePublication;
using lumaidd::protocol::kSharedTextureSlotCount;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr AdapterLuid kAdapter{42, -5};
constexpr FramePublication kFrame{7, 10, 2, 31, 32};
constexpr FrameCompletion kSentinel{91, 92, 1};
const HRESULT kCancelled = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
constexpr HRESULT kInvalidData = ERROR_INVALID_DATA; // Raw Win32 code, as reported for comparisons.

bool Unchanged(const FrameCompletion& c) { return c.generation == 91 && c.frameNumber == 92 && c.slotIndex == 1; }
bool Is(ResourceResult r, ResourceFault fault, HRESULT hr)
{
    return r.fault == fault && r.detail == static_cast<std::uint32_t>(hr);
}
std::uint64_t Count(bool counted) { return counted ? 1 : 0; }
ipc::Resources Offer(bool portrait, AdapterLuid adapter = kAdapter)
{
    ipc::Resources r{7, portrait ? 1668u : 2420u, portrait ? 2420u : 1668u, DXGI_FORMAT_B8G8R8A8_UNORM, adapter};
    for (std::uint32_t i = 0; i < r.names.size(); ++i) r.names[i] = ipc::MakeResourceName(7, {0xba, 0xef}, i);
    return r;
}
FrameReceiverConfig Config(bool portrait, FrameMode mode = FrameMode::Cpu)
{
    FrameReceiverConfig config;
    config.width = portrait ? 1668u : 2420u;
    config.height = portrait ? 2420u : 1668u;
    config.adapter = kAdapter;
    config.mode = mode;
    return config;
}

// Real COM objects on WARP (no GPU needed), only used as distinct device/texture identities.
struct Warp {
    ComPtr<ID3D11Device> caller, own;
    ComPtr<ID3D11Texture2D> texture;
    AdapterLuid luid{};
    bool ok{};
};
HRESULT CreateWarpDevice(ComPtr<ID3D11Device>& device)
{
    return D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                             D3D11_SDK_VERSION, device.GetAddressOf(), nullptr, nullptr);
}
const Warp& WarpObjects()
{
    static const Warp warp = [] {
        Warp w;
        if (CreateWarpDevice(w.caller) != S_OK || CreateWarpDevice(w.own) != S_OK) return w;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = desc.Height = 16;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (w.own->CreateTexture2D(&desc, nullptr, w.texture.GetAddressOf()) != S_OK) return w;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC adapterDesc{};
        if (w.caller.As(&dxgi) != S_OK || dxgi->GetAdapter(adapter.GetAddressOf()) != S_OK ||
            adapter->GetDesc(&adapterDesc) != S_OK) return w;
        w.luid = {adapterDesc.AdapterLuid.LowPart, adapterDesc.AdapterLuid.HighPart};
        w.ok = true;
        return w;
    }();
    return warp;
}
ULONG References(IUnknown* object)
{
    object->AddRef();
    return object->Release();
}

// No real device, named resource or mutex. Check ownership and which operations
// happened; just seeing an HRESULT isn't enough (e.g. an erroneous release after timeout).
// ops: a=Acquire c=Copy s=post-copy DeviceStatus m=TryMap r=Release d=post-release DeviceStatus u=Unmap
class Fake final : public detail::TextureBackend {
    enum class Ownership { Free, Held, DiscardOnly };
    Ownership ownership{Ownership::Free};
public:
    explicit Fake(const ipc::Resources& r) : offer(r), deviceAdapter(r.adapter), resourceAdapter(r.adapter) {
        desc.Width = r.width; desc.Height = r.height; desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        pitch = r.width * 4 + 23;
    }
    HRESULT CreateDevice(AdapterLuid target, ID3D11Device* external, AdapterLuid& out,
                         const detail::TextureBudget&) noexcept override {
        ok &= !created && !refs;
        ++creates; createTarget = target; createExternal = external;
        if (failure == TextureStep::Device) return injected;
        device = external ? external : ownDevice; created = true;
        out = deviceAdapter;
        return S_OK;
    }
    HRESULT OpenByName(std::uint32_t slot, const ipc::ResourceName& name) noexcept override {
        ok &= created && slot == refs && name == offer.names[slot];
        ++openCalls;
        if (slot == badSlot && failure == TextureStep::OpenByName) return injected;
        ++refs;
        if (hook) hook(TextureStep::OpenByName);
        return S_OK;
    }
    HRESULT Describe(std::uint32_t slot, D3D11_TEXTURE2D_DESC& d, AdapterLuid& out,
                     const detail::TextureBudget&) noexcept override {
        ok &= slot < refs;
        out = slot == badSlot ? resourceAdapter : offer.adapter;
        d = desc;
        if (slot == badSlot && failure == TextureStep::Description) return injected;
        return S_OK;
    }
    HRESULT QueryMutex(std::uint32_t slot) noexcept override {
        ok &= slot == locks && slot < refs;
        if (slot == badSlot && failure == TextureStep::MutexInterface) return injected;
        ++locks;
        return S_OK;
    }
    HRESULT CreateOutput(const D3D11_TEXTURE2D_DESC& d) noexcept override {
        ok &= refs == kSharedTextureSlotCount && locks == refs && !output && d.Width == offer.width &&
            d.Height == offer.height && static_cast<UINT>(d.Format) == offer.format && d.MipLevels == 1 &&
            d.ArraySize == 1 && d.SampleDesc.Count == 1 && !d.SampleDesc.Quality && !d.MiscFlags;
        if (gpuOutput) {
            ok &= d.Usage == D3D11_USAGE_DEFAULT && !d.CPUAccessFlags &&
                d.BindFlags == (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        } else {
            ok &= d.Usage == D3D11_USAGE_STAGING && d.CPUAccessFlags == D3D11_CPU_ACCESS_READ && !d.BindFlags;
        }
        if (failure == TextureStep::Staging) return injected;
        output = true;
        if (hook) hook(TextureStep::Staging);
        return S_OK;
    }
    HRESULT Acquire(std::uint32_t index, std::uint64_t key, DWORD ms) noexcept override {
        ops += 'a'; ok &= output && ownership == Ownership::Free && !mapped && index < locks && ms <= 16;
        acquireMs = ms; lastSlot = index; acquireKey = key; afterRelease = false;
        if (failure == TextureStep::Acquire) return injected;
        ownership = Ownership::Held;
        if (hook) hook(TextureStep::Acquire);
        return S_OK;
    }
    HRESULT Copy(std::uint32_t index, bool flush) noexcept override {
        ops += 'c'; ok &= ownership == Ownership::Held && !mapped && index == lastSlot && flush == !gpuOutput;
        return failure == TextureStep::Copy ? injected : S_OK;
    }
    HRESULT TryMap(D3D11_MAPPED_SUBRESOURCE& view) noexcept override {
        ops += 'm'; ok &= ownership == Ownership::Held && output && !mapped && !gpuOutput;
        if (busy) { --busy; if (onBusy) onBusy(); return DXGI_ERROR_WAS_STILL_DRAWING; }
        if (failure == TextureStep::Map) { if (injected == DXGI_ERROR_WAS_STILL_DRAWING && onBusy) onBusy(); return injected; }
        mapped = true; view.pData = source.data(); view.RowPitch = pitch;
        if (hook) hook(TextureStep::Map);
        return S_OK;
    }
    HRESULT Release(std::uint32_t index, std::uint64_t key) noexcept override {
        ops += 'r'; ok &= ownership == Ownership::Held && index == lastSlot &&
            index == publication.slotIndex && key == publication.releaseKey;
        if (lateCleanup) ++*lateCleanup;
        releaseKey = key; afterRelease = true;
        ownership = unlock == S_OK ? Ownership::Free : Ownership::DiscardOnly;
        if (unlock == S_OK) ++successfulReleases;
        return unlock;
    }
    HRESULT DeviceStatus() noexcept override {
        ok &= created && output;
        if (ownership == Ownership::Held) { ops += 's'; ok &= !mapped; return postCopyStatus; }
        if (afterRelease) {
            ops += 'd'; ok &= ownership == Ownership::Free && mapped == !gpuOutput;
            if (hook) hook(TextureStep::Readback);
            return failure == TextureStep::Readback ? injected : S_OK;
        }
        ++commitProbes; ok &= ownership == Ownership::Free && !mapped;
        if (hook) hook(TextureStep::Device);
        return commitStatus;
    }
    void Unmap() noexcept override {
        ops += 'u'; ok &= ownership != Ownership::Held && mapped;
        if (lateCleanup) ++*lateCleanup;
        mapped = false;
    }
    void Clear() noexcept override {
        ok &= ownership != Ownership::Held && !mapped;
        if (lateCleanup) ++*lateCleanup;
        if (ownership == Ownership::DiscardOnly) ++discardedLocks;
        ownership = Ownership::Free;
        lastOutput = output; lastRefs = refs; lastLocks = locks; ++clears;
        device = nullptr; created = output = afterRelease = false; refs = locks = 0;
    }
    ID3D11Device* Device() const noexcept override { return device; }
    ID3D11Texture2D* Output() const noexcept override { return output ? outputTexture : nullptr; }
    void MakeImage() {
        source.resize(static_cast<std::size_t>(pitch) * desc.Height, static_cast<std::uint8_t>(0xee));
        for (std::size_t y = 0; y < desc.Height; ++y)
            std::fill_n(source.data() + y * pitch, std::size_t{desc.Width} * 4, static_cast<std::uint8_t>(y));
    }

    const ipc::Resources& offer;
    std::function<void(TextureStep)> hook;
    std::function<void()> onBusy; // Called on every STILL_DRAWING answer from TryMap.
    AdapterLuid deviceAdapter, resourceAdapter, createTarget{};
    ID3D11Device* ownDevice{};         // Returned as the receiver-created device.
    ID3D11Device* createExternal{};    // The 'external' argument of the last CreateDevice.
    ID3D11Device* device{};
    ID3D11Texture2D* outputTexture{};  // Returned by Output() while the output exists.
    D3D11_TEXTURE2D_DESC desc{};
    TextureStep failure{};
    std::uint32_t badSlot{1};
    HRESULT injected{E_ACCESSDENIED}, unlock{S_OK}, commitStatus{S_OK}, postCopyStatus{S_OK};
    FramePublication publication{};
    DWORD acquireMs{INFINITE};
    unsigned* lateCleanup{}; // Optional witness that outlives the receiver and observes even its destructor.
    unsigned commitProbes{}, successfulReleases{}, discardedLocks{};
    std::string ops;
    std::vector<std::uint8_t> source;
    UINT pitch{}, busy{};
    bool ok{true}, created{}, gpuOutput{}, mapped{}, output{}, lastOutput{}, afterRelease{};
    unsigned creates{}, openCalls{}, refs{}, locks{}, lastRefs{}, lastLocks{}, clears{}, lastSlot{};
    std::uint64_t acquireKey{}, releaseKey{};
};

struct Run {
    Run(FrameReceiverConfig config, const ipc::Resources& r) : offer(r), gpu(new Fake(offer)), receiver(config)
    {
        gpu->gpuOutput = config.mode == FrameMode::Gpu;
        detail::FrameReceiverTestAccess::Inject(receiver, std::unique_ptr<detail::TextureBackend>(gpu));
    }
    explicit Run(bool portrait = false) : Run(Config(portrait), Offer(portrait)) {}
    ResourceResult Open(std::stop_token stop = {}, Deadline end = Clock::now() + 5s) {
        return receiver.Open(offer, stop, end);
    }
    ResourceResult Consume(FramePublication f = kFrame, std::stop_token stop = {}, Deadline end = Clock::now() + 5s) {
        gpu->publication = f; // Independently check every attempted unlock, including failure cleanup.
        return receiver.Consume(f, completion, stop, end);
    }
    ipc::Resources offer;
    Fake* gpu;
    FrameReceiver receiver;
    FrameCompletion completion{kSentinel};
};

int GoodReadback()
{
    for (const bool portrait : {false, true}) {
        Run r(portrait);
        r.gpu->MakeImage();
        r.gpu->busy = 1;
        LUMAIDD_TEST_ASSERT(r.receiver.LatestCpuFrame().bytes.empty() && !r.receiver.Device());
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.gpu->refs == 3 && r.gpu->commitProbes == 1);
        LUMAIDD_TEST_ASSERT(r.receiver.LatestCpuFrame().bytes.empty()); // Nothing received in this generation yet.
        LUMAIDD_TEST_ASSERT(r.Consume().fault == ResourceFault::None && ipc::Matches(kFrame, r.completion));
        LUMAIDD_TEST_ASSERT(r.gpu->ops == "acsmmrd" && r.gpu->lastSlot == kFrame.slotIndex &&
            r.gpu->acquireKey == kFrame.acquireKey && r.gpu->releaseKey == kFrame.releaseKey);
        const auto view = r.receiver.LatestCpuFrame();
        LUMAIDD_TEST_ASSERT(view.width == r.offer.width && view.height == r.offer.height && view.stride == r.gpu->pitch &&
            view.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM);
        const auto rowBytes = std::size_t{view.width} * 4;
        LUMAIDD_TEST_ASSERT(view.stride > rowBytes && view.bytes.size() == (view.height - 1) * view.stride + rowBytes);
        for (std::size_t y = 0; y < view.height; ++y) {
            const auto row = view.bytes.subspan(y * view.stride, rowBytes);
            LUMAIDD_TEST_ASSERT(std::all_of(row.begin(), row.end(), [y](auto b) { return b == static_cast<std::uint8_t>(y); }));
        }
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.lastMapPolls == 2 && diag.openFailures == 0 && diag.readbackFailures == 0 &&
            diag.synchronizationFailures == 0 && diag.recoveries == 0 && diag.lastFailure.step == TextureStep::None);
        const FramePublication skipped{7, 15, 0, 71, 72};
        LUMAIDD_TEST_ASSERT(r.Consume(skipped).fault == ResourceFault::None && ipc::Matches(skipped, r.completion));
        r.completion = kSentinel;
        LUMAIDD_TEST_ASSERT(r.Consume(skipped).fault == ResourceFault::InvalidDescription && Unchanged(r.completion));
        LUMAIDD_TEST_ASSERT(r.gpu->ops == "acsmmrduacsmrdu" && r.gpu->clears == 1 && r.gpu->ok &&
            r.receiver.LatestCpuFrame().bytes.empty());
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 1 && r.gpu->lastRefs == 3 && r.gpu->lastLocks == 3);
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.Consume().fault == ResourceFault::None);
        r.receiver.Reset(); r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.receiver.Diagnostics().recoveries == 1 && r.gpu->clears == 2 && r.gpu->ok);
    }
    return 0;
}

int OpenFailures()
{
    for (auto step : {TextureStep::OpenByName, TextureStep::Description, TextureStep::MutexInterface, TextureStep::Staging}) {
        for (unsigned slot : {0u, 1u}) {
            Run r;
            r.gpu->failure = step; r.gpu->badSlot = slot;
            r.gpu->injected = step == TextureStep::OpenByName && slot == 1 ? DXGI_ERROR_DEVICE_REMOVED : E_ACCESSDENIED;
            const auto expected = step == TextureStep::OpenByName ? ResourceFault::OpenByName :
                step == TextureStep::Description ? ResourceFault::Other :
                step == TextureStep::MutexInterface ? ResourceFault::Synchronization : ResourceFault::Readback;
            LUMAIDD_TEST_ASSERT(Is(r.Open(), expected, r.gpu->injected));
            const auto diag = r.receiver.Diagnostics();
            LUMAIDD_TEST_ASSERT(diag.openFailures == 1 && diag.lastFailure.step == step &&
                Is(diag.lastFailure.error, expected, r.gpu->injected) &&
                diag.lastFailure.slotIndex == (step == TextureStep::Staging ? kSharedTextureSlotCount : slot) &&
                diag.generation == 7 && diag.width == r.offer.width && diag.height == r.offer.height && diag.adapter == kAdapter);
            // Every slot opened so far was released by exactly one Clear.
            LUMAIDD_TEST_ASSERT(r.gpu->clears == 1 && r.gpu->lastRefs == (step == TextureStep::Staging ? 3 :
                slot + (step == TextureStep::OpenByName ? 0 : 1)) && r.gpu->refs == 0 && !r.gpu->created);
            LUMAIDD_TEST_ASSERT(r.gpu->lastLocks == (step == TextureStep::Staging ? 3 : slot) &&
                !r.gpu->lastOutput && r.gpu->commitProbes == 0 && !r.receiver.Device());
            LUMAIDD_TEST_ASSERT(r.Consume().fault != ResourceFault::None && r.gpu->ops.empty() && Unchanged(r.completion));
            r.receiver.Reset();
            LUMAIDD_TEST_ASSERT(r.gpu->ok && r.gpu->clears == 1 && !r.gpu->created);
        }
    }
    // Device creation failure: no slot is opened; device loss codes map to DeviceLost.
    for (const HRESULT hr : {E_FAIL, DXGI_ERROR_DEVICE_REMOVED}) {
        Run r;
        r.gpu->failure = TextureStep::Device; r.gpu->injected = hr;
        LUMAIDD_TEST_ASSERT(Is(r.Open(), hr == E_FAIL ? ResourceFault::Other : ResourceFault::DeviceLost, hr));
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.openFailures == 1 && diag.lastFailure.step == TextureStep::Device &&
            r.gpu->openCalls == 0 && r.gpu->clears == 1 && r.gpu->ok);
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 1);
    }
    return 0;
}

int CommitProbes()
{
    const HRESULT reasons[]{DXGI_ERROR_DEVICE_RESET, DXGI_ERROR_INVALID_CALL, S_FALSE};
    for (const HRESULT reason : reasons) {
        Run r;
        r.gpu->commitStatus = reason;
        LUMAIDD_TEST_ASSERT(Is(r.Open(), ResourceFault::DeviceLost, reason));
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.openFailures == 1 && diag.lastFailure.step == TextureStep::Device &&
            Is(diag.lastFailure.error, ResourceFault::DeviceLost, reason));
        LUMAIDD_TEST_ASSERT(r.gpu->commitProbes == 1 && r.gpu->clears == 1 && r.gpu->lastOutput &&
            r.gpu->lastLocks == 3 && r.gpu->lastRefs == 3 && !r.gpu->created && !r.gpu->output && r.gpu->ok);
        LUMAIDD_TEST_ASSERT(r.Consume().fault == ResourceFault::InvalidDescription && Unchanged(r.completion) &&
            r.gpu->ops.empty() && r.gpu->commitProbes == 1 && r.receiver.LatestCpuFrame().bytes.empty());
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 1);
    }
    return 0;
}

int Metadata()
{
    for (unsigned which = 0; which < 4; ++which) {
        Run r;
        switch (which) {
        case 0: std::swap(r.offer.width, r.offer.height); break; // Legal wire mode, not configured.
        case 1: r.offer.format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
        case 2: r.offer.generation = 0; break;
        case 3: std::swap(r.offer.names[0], r.offer.names[1]); break;
        }
        const auto opened = r.Open();
        LUMAIDD_TEST_ASSERT(Is(opened, ResourceFault::InvalidDescription, kInvalidData) && r.gpu->creates == 0 &&
            r.receiver.Diagnostics().lastFailure.step == TextureStep::Offer);
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 0 && r.gpu->ok);
    }
    for (unsigned which = 0; which < 3; ++which) {
        Run r;
        if (!which) ++r.offer.adapter.highPart;
        else if (which == 1) ++r.gpu->deviceAdapter.lowPart;
        else ++r.gpu->resourceAdapter.highPart;
        const auto opened = r.Open();
        LUMAIDD_TEST_ASSERT(Is(opened, ResourceFault::AdapterLuidMismatch, kInvalidData));
        const auto failure = r.receiver.Diagnostics().lastFailure;
        LUMAIDD_TEST_ASSERT(failure.step == (which == 0 ? TextureStep::Offer : which == 1 ? TextureStep::Device :
            TextureStep::Description) && failure.slotIndex == (which == 2 ? 1u : kSharedTextureSlotCount));
        LUMAIDD_TEST_ASSERT(r.gpu->openCalls == (which == 2 ? 2u : 0u) && r.gpu->creates == (which ? 1u : 0u) &&
            r.gpu->ok && !r.gpu->created);
        r.receiver.Reset();
    }
    for (unsigned which = 0; which < 11; ++which) {
        Run r;
        auto& d = r.gpu->desc;
        switch (which) {
        case 0: ++d.Width; break; case 1: --d.Height; break;
        case 2: d.Format = DXGI_FORMAT_B8G8R8X8_UNORM; break; case 3: ++d.MipLevels; break;
        case 4: ++d.ArraySize; break; case 5: ++d.SampleDesc.Count; break;
        case 6: ++d.SampleDesc.Quality; break; case 7: d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE; break;
        case 8: d.MiscFlags |= D3D11_RESOURCE_MISC_RESTRICTED_CONTENT; break;
        case 9: d.Usage = D3D11_USAGE_STAGING; break; case 10: d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; break;
        }
        LUMAIDD_TEST_ASSERT(Is(r.Open(), ResourceFault::InvalidDescription, kInvalidData) &&
            r.receiver.Diagnostics().lastFailure.step == TextureStep::Description &&
            r.receiver.Diagnostics().lastFailure.slotIndex == 0 && r.gpu->lastRefs == 1 && !r.gpu->lastLocks);
        r.receiver.Reset();
    }
    return 0;
}

int Publications()
{
    for (unsigned which = 0; which < 8; ++which) {
        Run r;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        auto f = kFrame;
        switch (which) {
        case 0: --f.generation; break; case 1: f.frameNumber = 0; break; case 2: f.slotIndex = 3; break;
        case 3: f.acquireKey = 0; f.releaseKey = 1; break; case 4: ++f.releaseKey; break;
        case 5: f.acquireKey = std::numeric_limits<std::uint64_t>::max(); f.releaseKey = 0; break;
        case 6: // Higher frame number is insufficient if keys have already been used.
            r.gpu->MakeImage();
            LUMAIDD_TEST_ASSERT(r.Consume().fault == ResourceFault::None);
            r.gpu->ops.clear(); r.completion = kSentinel; ++f.frameNumber; break;
        case 7: // Fresh keys are insufficient if the frame number does not advance.
            r.gpu->MakeImage();
            LUMAIDD_TEST_ASSERT(r.Consume().fault == ResourceFault::None);
            r.gpu->ops.clear(); r.completion = kSentinel; f.acquireKey = 41; f.releaseKey = 42; break;
        }
        LUMAIDD_TEST_ASSERT(Is(r.Consume(f), ResourceFault::InvalidDescription, kInvalidData) && Unchanged(r.completion));
        const auto failure = r.receiver.Diagnostics().lastFailure;
        LUMAIDD_TEST_ASSERT(failure.step == TextureStep::Publication && failure.slotIndex == f.slotIndex);
        LUMAIDD_TEST_ASSERT(r.gpu->ops == (which >= 6 ? "u" : "") && r.receiver.LatestCpuFrame().bytes.empty() &&
            r.gpu->clears == 1 && r.gpu->ok);
        r.receiver.Reset();
    }
    return 0;
}

int ConsumeFailures()
{
    struct Case { TextureStep step; HRESULT hr; ResourceFault fault; const char* ops; bool postCopyQuery{}; };
    for (auto c : {Case{TextureStep::Acquire, static_cast<HRESULT>(WAIT_TIMEOUT), ResourceFault::Synchronization, "a"},
                   Case{TextureStep::Acquire, static_cast<HRESULT>(WAIT_ABANDONED), ResourceFault::Synchronization, "a"},
                   Case{TextureStep::Acquire, DXGI_ERROR_DEVICE_RESET, ResourceFault::DeviceLost, "a"},
                   Case{TextureStep::Copy, DXGI_ERROR_DEVICE_HUNG, ResourceFault::DeviceLost, "acr"},
                   Case{TextureStep::Copy, DXGI_ERROR_INVALID_CALL, ResourceFault::Readback, "acr"},
                   Case{TextureStep::Copy, DXGI_ERROR_INVALID_CALL, ResourceFault::DeviceLost, "acsr", true},
                   Case{TextureStep::Copy, S_FALSE, ResourceFault::DeviceLost, "acsr", true},
                   Case{TextureStep::Map, DXGI_ERROR_INVALID_CALL, ResourceFault::Readback, "acsmr"},
                   Case{TextureStep::Map, E_FAIL, ResourceFault::Readback, "acsmr"},
                   Case{TextureStep::Release, E_ACCESSDENIED, ResourceFault::Synchronization, "acsmru"},
                   Case{TextureStep::Readback, DXGI_ERROR_INVALID_CALL, ResourceFault::DeviceLost, "acsmrdu"},
                   Case{TextureStep::Readback, DXGI_ERROR_DEVICE_REMOVED, ResourceFault::DeviceLost, "acsmrdu"}}) {
        Run r;
        if (c.postCopyQuery) r.gpu->postCopyStatus = c.hr;
        else { r.gpu->failure = c.step; r.gpu->injected = c.hr; }
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.gpu->commitProbes == 1);
        if (c.step == TextureStep::Readback) r.gpu->MakeImage();
        if (c.step == TextureStep::Release || c.step == TextureStep::Copy) r.gpu->unlock = E_ACCESSDENIED;
        LUMAIDD_TEST_ASSERT(Is(r.Consume(), c.fault, c.hr) && Unchanged(r.completion));
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.lastFailure.step == c.step && diag.lastFailure.slotIndex == 2 && diag.openFailures == 0 &&
            Is(diag.lastFailure.error, c.fault, c.hr));
        if (c.step == TextureStep::Release || c.step == TextureStep::Copy)
            LUMAIDD_TEST_ASSERT(diag.lastReleaseFailure.step == TextureStep::Release && diag.lastReleaseFailure.slotIndex == 2 &&
                Is(diag.lastReleaseFailure.error, ResourceFault::Synchronization, E_ACCESSDENIED));
        else
            LUMAIDD_TEST_ASSERT(diag.lastReleaseFailure.step == TextureStep::None);
        LUMAIDD_TEST_ASSERT(diag.synchronizationFailures == Count(c.step == TextureStep::Acquire ||
            c.step == TextureStep::Release || c.step == TextureStep::Copy));
        LUMAIDD_TEST_ASSERT(diag.readbackFailures == Count(c.step == TextureStep::Copy || c.step == TextureStep::Map ||
            c.step == TextureStep::Readback));
        LUMAIDD_TEST_ASSERT(r.gpu->ops == c.ops && r.gpu->ok && r.gpu->clears == 1 && r.gpu->commitProbes == 1);
        LUMAIDD_TEST_ASSERT(r.gpu->discardedLocks == static_cast<unsigned>(c.step == TextureStep::Copy || c.step == TextureStep::Release) &&
            r.gpu->successfulReleases == static_cast<unsigned>(c.step == TextureStep::Map || c.step == TextureStep::Readback));
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 1);
        // Recovery: the next successful Open is counted once.
        r.gpu->failure = TextureStep::None; r.gpu->postCopyStatus = S_OK; r.gpu->unlock = S_OK;
        r.gpu->MakeImage();
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.receiver.Diagnostics().recoveries == 1);
        LUMAIDD_TEST_ASSERT(r.Consume().fault == ResourceFault::None && ipc::Matches(kFrame, r.completion));
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.receiver.Diagnostics().recoveries == 1 && r.gpu->ok);
    }
    Run shortPitch;
    shortPitch.gpu->source.resize(1); shortPitch.gpu->pitch = 1;
    LUMAIDD_TEST_ASSERT(shortPitch.Open().fault == ResourceFault::None &&
        Is(shortPitch.Consume(), ResourceFault::Readback, HRESULT_FROM_WIN32(ERROR_INVALID_DATA)) &&
        Unchanged(shortPitch.completion));
    LUMAIDD_TEST_ASSERT(shortPitch.gpu->ops == "acsmru" && shortPitch.gpu->ok && shortPitch.receiver.LatestCpuFrame().bytes.empty() &&
        shortPitch.receiver.Diagnostics().lastFailure.step == TextureStep::Readback);
    shortPitch.receiver.Reset();
    return 0;
}

int RevokedGeneration(bool failUnlock, unsigned& lateCleanup)
{
    Run r;
    r.gpu->MakeImage();
    LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.Consume().fault == ResourceFault::None &&
        !r.receiver.LatestCpuFrame().bytes.empty());
    r.gpu->ops.clear(); r.completion = kSentinel;
    if (failUnlock) r.gpu->unlock = E_ACCESSDENIED;
    else { r.gpu->failure = TextureStep::Acquire; r.gpu->injected = WAIT_TIMEOUT; }
    const FramePublication second{7, 11, 0, 33, 34};
    const HRESULT expected = failUnlock ? E_ACCESSDENIED : static_cast<HRESULT>(WAIT_TIMEOUT);
    LUMAIDD_TEST_ASSERT(Is(r.Consume(second), ResourceFault::Synchronization, expected));
    LUMAIDD_TEST_ASSERT(r.gpu->ops == (failUnlock ? "uacsmru" : "ua") && r.gpu->successfulReleases == 1 &&
        r.gpu->discardedLocks == (failUnlock ? 1u : 0u) && r.gpu->clears == 1 && r.gpu->ok &&
        r.receiver.LatestCpuFrame().bytes.empty() && Unchanged(r.completion));

    // Before any external Reset, offer a valid later frame with no injected fault.
    // Nothing may touch this generation, even to clean it up a second time.
    r.gpu->lateCleanup = &lateCleanup;
    const auto ops = r.gpu->ops;
    r.gpu->failure = TextureStep::None; r.gpu->unlock = S_OK;
    const FramePublication third{7, 12, 1, 35, 36};
    LUMAIDD_TEST_ASSERT(r.Consume(third).fault == ResourceFault::InvalidDescription && Unchanged(r.completion) &&
        r.gpu->ops == ops && r.gpu->commitProbes == 1 && r.gpu->ok && !r.gpu->created &&
        r.receiver.LatestCpuFrame().bytes.empty());
    r.receiver.Reset();
    return 0;
}

int AcquireWaits()
{
    // No clock seam: the wait is derived from the real remaining time to the deadline.
    // Floor to whole milliseconds, at most 16; at or past the deadline Acquire is not called.
    struct Case { std::chrono::microseconds remaining; DWORD low, high; bool mayCall, mustCall; };
    for (const auto c : {Case{50ms, 16, 16, true, true}, Case{10500us, 5, 10, true, true}, Case{500us, 0, 0, true, false},
                         Case{0us, 0, 0, false, false}, Case{-1ms, 0, 0, false, false}}) {
        Run r;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        r.gpu->failure = TextureStep::Acquire; r.gpu->injected = WAIT_TIMEOUT;
        LUMAIDD_TEST_ASSERT(Is(r.Consume(kFrame, {}, Clock::now() + c.remaining), ResourceFault::Synchronization, WAIT_TIMEOUT));
        const bool called = r.gpu->ops == "a";
        LUMAIDD_TEST_ASSERT(r.gpu->ops.size() == (called ? 1u : 0u) && (called || !c.mustCall) && (!called || c.mayCall));
        LUMAIDD_TEST_ASSERT(!called || (r.gpu->acquireMs >= c.low && r.gpu->acquireMs <= c.high));
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.synchronizationFailures == 1 && diag.lastFailure.step == TextureStep::Acquire &&
            r.gpu->ok && r.gpu->successfulReleases == 0 && r.gpu->clears == 1 && Unchanged(r.completion));
    }
    // An abandoned keyed mutex is a failed acquisition: never released, never completed.
    Run abandoned;
    LUMAIDD_TEST_ASSERT(abandoned.Open().fault == ResourceFault::None);
    abandoned.gpu->failure = TextureStep::Acquire; abandoned.gpu->injected = WAIT_ABANDONED;
    LUMAIDD_TEST_ASSERT(Is(abandoned.Consume(), ResourceFault::Synchronization, WAIT_ABANDONED) && Unchanged(abandoned.completion));
    LUMAIDD_TEST_ASSERT(abandoned.gpu->ops == "a" && abandoned.gpu->acquireMs == 16 && abandoned.gpu->ok &&
        abandoned.gpu->clears == 1 && abandoned.receiver.Diagnostics().synchronizationFailures == 1);
    return 0;
}

int Budgets()
{
    Run expired;
    LUMAIDD_TEST_ASSERT(Is(expired.Open({}, Clock::now()), ResourceFault::Other, WAIT_TIMEOUT) && !expired.gpu->creates &&
        expired.receiver.Diagnostics().lastFailure.step == TextureStep::Offer);
    expired.receiver.Reset();
    LUMAIDD_TEST_ASSERT(expired.Open().fault == ResourceFault::None);
    LUMAIDD_TEST_ASSERT(Is(expired.Consume(kFrame, {}, Clock::now()), ResourceFault::Synchronization, WAIT_TIMEOUT) &&
        expired.gpu->ops.empty() && Unchanged(expired.completion));
    expired.receiver.Reset();
    for (auto step : {TextureStep::OpenByName, TextureStep::Staging, TextureStep::Device,
                      TextureStep::Acquire, TextureStep::Map, TextureStep::Readback}) {
        Run r;
        std::stop_source source;
        r.gpu->hook = [source, step](TextureStep at) {
            if (at == step) { auto copy = source; copy.request_stop(); }
        };
        const auto opened = r.Open(source.get_token());
        if (step == TextureStep::OpenByName) {
            LUMAIDD_TEST_ASSERT(Is(opened, ResourceFault::Other, kCancelled) && r.gpu->lastRefs == 1 && !r.gpu->lastLocks);
        } else if (step == TextureStep::Staging || step == TextureStep::Device) {
            LUMAIDD_TEST_ASSERT(Is(opened, ResourceFault::Readback, kCancelled) && r.gpu->lastOutput &&
                r.gpu->commitProbes == (step == TextureStep::Device ? 1u : 0u));
        } else {
            LUMAIDD_TEST_ASSERT(opened.fault == ResourceFault::None);
            r.gpu->MakeImage();
            LUMAIDD_TEST_ASSERT(Is(r.Consume(kFrame, source.get_token()), ResourceFault::Readback, kCancelled));
            LUMAIDD_TEST_ASSERT(r.gpu->ops == (step == TextureStep::Acquire ? "ar" :
                step == TextureStep::Map ? "acsmru" : "acsmrdu") && r.gpu->successfulReleases == 1);
        }
        LUMAIDD_TEST_ASSERT(Unchanged(r.completion) && r.gpu->ok && r.gpu->clears == 1 && !r.receiver.Device());
        r.receiver.Reset();
    }
    Run busy;
    LUMAIDD_TEST_ASSERT(busy.Open().fault == ResourceFault::None);
    busy.gpu->failure = TextureStep::Map; busy.gpu->injected = DXGI_ERROR_WAS_STILL_DRAWING;
    LUMAIDD_TEST_ASSERT(Is(busy.Consume(kFrame, {}, Clock::now() + 100ms), ResourceFault::Readback, DXGI_ERROR_WAS_STILL_DRAWING));
    LUMAIDD_TEST_ASSERT(busy.gpu->ops.starts_with("acsm") && busy.gpu->ops.back() == 'r' &&
        Unchanged(busy.completion) && busy.gpu->clears == 1 && busy.gpu->ok);
    busy.receiver.Reset();
    return 0;
}

int MapPolling()
{
    // Many STILL_DRAWING answers, then success inside the deadline. One acquire/copy/release,
    // one TryMap per answer, and the waits are ~1 ms each rather than coarse timer ticks.
    constexpr unsigned kBusyPolls = 8;
    {
        Run r;
        r.gpu->MakeImage();
        r.gpu->busy = kBusyPolls;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        const auto start = Clock::now();
        LUMAIDD_TEST_ASSERT(r.Consume(kFrame, {}, start + 5s).fault == ResourceFault::None);
        const auto elapsed = Clock::now() - start;
        LUMAIDD_TEST_ASSERT(ipc::Matches(kFrame, r.completion) && r.gpu->ok);
        LUMAIDD_TEST_ASSERT(r.gpu->ops == "acs" + std::string(kBusyPolls + 1, 'm') + "rd" &&
            r.gpu->successfulReleases == 1 && r.gpu->clears == 0 && !r.receiver.LatestCpuFrame().bytes.empty());
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.lastMapPolls == kBusyPolls + 1 && diag.readbackFailures == 0);
        // Loose bounds (high-resolution timers may fire a fraction of a ms early): a real wait took
        // place, yet it is nowhere near 8 coarse (15.6 ms) system ticks.
        if (!RunningOnCi()) {
            LUMAIDD_TEST_ASSERT(diag.lastMapWait >= 2ms && diag.lastMapWait <= elapsed);
            LUMAIDD_TEST_ASSERT(diag.lastAcquire >= 0us && diag.lastAcquire <= elapsed);
            LUMAIDD_TEST_ASSERT(elapsed >= 2ms && elapsed < 1s);
        }
        // The next Consume starts its sub-metrics from zero.
        const FramePublication next{7, 11, 0, 33, 34};
        LUMAIDD_TEST_ASSERT(r.Consume(next).fault == ResourceFault::None && r.receiver.Diagnostics().lastMapPolls == 1);
    }
    {
        // Never ready: the original busy HRESULT is reported at the single absolute deadline.
        Run r;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        r.gpu->failure = TextureStep::Map; r.gpu->injected = DXGI_ERROR_WAS_STILL_DRAWING;
        const auto start = Clock::now();
        const auto result = r.Consume(kFrame, {}, start + 40ms);
        const auto elapsed = Clock::now() - start;
        LUMAIDD_TEST_ASSERT(Is(result, ResourceFault::Readback, DXGI_ERROR_WAS_STILL_DRAWING) && Unchanged(r.completion));
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.lastFailure.step == TextureStep::Map);
        if (!RunningOnCi()) {
            LUMAIDD_TEST_ASSERT(elapsed >= 39ms && elapsed < 1s);
            LUMAIDD_TEST_ASSERT(diag.lastMapPolls >= 2 && diag.lastMapPolls <= 100);
            LUMAIDD_TEST_ASSERT(diag.lastMapWait >= 30ms && diag.lastMapWait <= elapsed);
        }
        LUMAIDD_TEST_ASSERT(r.gpu->ops.back() == 'r' && r.gpu->successfulReleases == 1 && r.gpu->ok && r.gpu->clears == 1);
    }
    return 0;
}

int StopDuringMapWait()
{
    Run r;
    LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
    r.gpu->busy = std::numeric_limits<UINT>::max();
    std::stop_source source;
    unsigned seen = 0;
    r.gpu->onBusy = [&] { if (++seen == 3) source.request_stop(); };
    const auto start = Clock::now();
    // A distant deadline: only the stop can end the wait, within about one poll interval.
    const auto result = r.Consume(kFrame, source.get_token(), start + 30s);
    const auto elapsed = Clock::now() - start;
    LUMAIDD_TEST_ASSERT(Is(result, ResourceFault::Readback, kCancelled));
    LUMAIDD_TEST_ASSERT(seen == 3 && Unchanged(r.completion));
    LUMAIDD_TEST_ASSERT(RunningOnCi() || elapsed < 1s);
    LUMAIDD_TEST_ASSERT(r.gpu->ops == "acsmmmr" && r.gpu->successfulReleases == 1 && r.gpu->ok && r.gpu->clears == 1);
    const auto diag = r.receiver.Diagnostics();
    // A stop is not a readback failure: nothing counted, nothing recorded, state rolled back.
    LUMAIDD_TEST_ASSERT(diag.lastMapPolls == 3 && diag.lastFailure.step == TextureStep::None && diag.readbackFailures == 0);
    return 0;
}

int StopAbortIsNotFailure()
{
    // Stop already requested before the keyed mutex, and stop requested after Map / during readback.
    for (const auto step : {TextureStep::Acquire, TextureStep::Map, TextureStep::Readback}) {
        Run r;
        r.gpu->MakeImage();
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        std::stop_source source;
        if (step == TextureStep::Acquire) source.request_stop();
        else r.gpu->hook = [source, step](TextureStep at) { if (at == step) { auto copy = source; copy.request_stop(); } };
        const auto result = r.Consume(kFrame, source.get_token());
        LUMAIDD_TEST_ASSERT(Is(result, step == TextureStep::Acquire ? ResourceFault::Synchronization : ResourceFault::Readback,
                               kCancelled) && Unchanged(r.completion));
        LUMAIDD_TEST_ASSERT(r.gpu->ops == (step == TextureStep::Acquire ? "" : step == TextureStep::Map ? "acsmru" : "acsmrdu"));
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.openFailures == 0 && diag.synchronizationFailures == 0 && diag.readbackFailures == 0 &&
            diag.lastFailure.step == TextureStep::None && diag.lastFailure.error.fault == ResourceFault::None &&
            diag.lastReleaseFailure.step == TextureStep::None);
        // Rolled back exactly as for a failure: no lock, mapping or device left behind.
        LUMAIDD_TEST_ASSERT(r.gpu->ok && r.gpu->clears == 1 && !r.gpu->mapped && !r.gpu->created &&
            r.receiver.LatestCpuFrame().bytes.empty() && !r.receiver.Device());
        // Not a failure, so the next successful Open is not counted as a recovery, and the receiver is reusable.
        r.gpu->hook = nullptr;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.Consume().fault == ResourceFault::None);
        LUMAIDD_TEST_ASSERT(ipc::Matches(kFrame, r.completion) && r.receiver.Diagnostics().recoveries == 0 && r.gpu->ok);
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->ok && r.gpu->clears == 2);
    }
    {
        // The same HRESULT from a real Map failure (no stop requested) is still a counted readback failure.
        Run r;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        r.gpu->failure = TextureStep::Map; r.gpu->injected = kCancelled;
        LUMAIDD_TEST_ASSERT(Is(r.Consume(), ResourceFault::Readback, kCancelled));
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.readbackFailures == 1 && diag.lastFailure.step == TextureStep::Map);
    }
    {
        // A deadline expiry during the Map poll is not a stop: still counted, original busy HRESULT kept.
        Run r;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        r.gpu->failure = TextureStep::Map; r.gpu->injected = DXGI_ERROR_WAS_STILL_DRAWING;
        std::stop_source never;
        LUMAIDD_TEST_ASSERT(Is(r.Consume(kFrame, never.get_token(), Clock::now() + 20ms), ResourceFault::Readback,
                               DXGI_ERROR_WAS_STILL_DRAWING));
        const auto diag = r.receiver.Diagnostics();
        LUMAIDD_TEST_ASSERT(diag.readbackFailures == 1 && diag.lastFailure.step == TextureStep::Map);
    }
    return 0;
}

int ResetContract(unsigned& lateCleanup)
{
    {
        // After Reset no slot, mutex, output, mapping or device is retained; a second Reset is a no-op.
        Run r;
        r.gpu->MakeImage();
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.Consume().fault == ResourceFault::None);
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->ops == "acsmrdu" && r.gpu->clears == 1 && r.gpu->lastRefs == 3 && r.gpu->lastLocks == 3 &&
            r.gpu->lastOutput && !r.gpu->created && !r.gpu->mapped && r.gpu->ok);
        LUMAIDD_TEST_ASSERT(r.receiver.LatestCpuFrame().bytes.empty() && !r.receiver.LatestGpuFrame().texture &&
            !r.receiver.Device());
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 1 && r.gpu->ops == "acsmrdu");
        // The generation is gone: its frames are rejected without touching the backend.
        LUMAIDD_TEST_ASSERT(r.Consume().fault == ResourceFault::InvalidDescription && r.gpu->ops == "acsmrdu");
    }
    {
        // Each Open needs its own Reset: a second Open without one is a state error and drops the first generation.
        Run r;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        LUMAIDD_TEST_ASSERT(Is(r.Open(), ResourceFault::Other, ERROR_INVALID_STATE) && r.gpu->creates == 1 &&
            r.gpu->clears == 1 && r.receiver.Diagnostics().lastFailure.step == TextureStep::Offer && r.gpu->ok);
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 1 && r.Open().fault == ResourceFault::None && r.gpu->creates == 2);
        r.receiver.Reset();
    }
    {
        // A partial Open already rolled back; the client's paired Reset adds nothing and the receiver is reusable.
        Run r;
        r.gpu->failure = TextureStep::OpenByName;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::OpenByName && r.gpu->clears == 1);
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 1);
        r.gpu->failure = TextureStep::None;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.gpu->refs == 3);
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(r.gpu->clears == 2 && r.gpu->refs == 0 && r.gpu->ok);
    }
    {
        // Destruction without Reset unmaps and clears exactly once (witness outlives the fake).
        Run r;
        r.gpu->MakeImage();
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.Consume().fault == ResourceFault::None);
        r.gpu->lateCleanup = &lateCleanup;
    }
    return 0;
}

int ConfigSize()
{
    // 0 accepts the offered size, in either orientation and per dimension.
    for (const bool portrait : {false, true}) {
        FrameReceiverConfig config = Config(portrait);
        config.width = config.height = 0;
        Run r(config, Offer(portrait));
        r.gpu->MakeImage();
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.Consume().fault == ResourceFault::None);
        const auto view = r.receiver.LatestCpuFrame();
        LUMAIDD_TEST_ASSERT(view.width == r.offer.width && view.height == r.offer.height && r.gpu->ok);
        r.receiver.Reset();
    }
    for (unsigned which = 0; which < 2; ++which) {
        FrameReceiverConfig config = Config(false);
        (which ? config.width : config.height) = 0;
        Run r(config, Offer(false));
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        r.receiver.Reset();
    }
    // A non-zero dimension must match exactly; checked before any device work.
    for (unsigned which = 0; which < 4; ++which) {
        FrameReceiverConfig config = Config(false);
        switch (which) {
        case 0: ++config.width; break;
        case 1: --config.height; break;
        case 2: config.width = 0; ++config.height; break;
        case 3: ++config.width; config.height = 0; break;
        }
        Run r(config, Offer(false));
        LUMAIDD_TEST_ASSERT(Is(r.Open(), ResourceFault::InvalidDescription, kInvalidData) && r.gpu->creates == 0 &&
            r.receiver.Diagnostics().lastFailure.step == TextureStep::Offer && r.receiver.Diagnostics().openFailures == 1);
        r.receiver.Reset();
    }
    return 0;
}

int AdapterSelection()
{
    constexpr AdapterLuid kRender{77, 3};
    {
        // All-zero LUID follows the driver's render adapter.
        FrameReceiverConfig config = Config(false);
        config.adapter = {};
        Run r(config, Offer(false, kRender));
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.gpu->createTarget == kRender &&
            r.receiver.Diagnostics().adapter == kRender && r.gpu->ok);
        r.receiver.Reset();
    }
    {
        // Matching non-zero LUID.
        FrameReceiverConfig config = Config(false);
        config.adapter = kRender;
        Run r(config, Offer(false, kRender));
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.gpu->createTarget == kRender);
        r.receiver.Reset();
    }
    {
        // Non-zero LUID that differs from the render adapter: rejected before any device work.
        FrameReceiverConfig config = Config(false);
        config.adapter = {kRender.lowPart + 1, kRender.highPart};
        Run r(config, Offer(false, kRender));
        const auto opened = r.Open();
        LUMAIDD_TEST_ASSERT(Is(opened, ResourceFault::AdapterLuidMismatch, kInvalidData) && r.gpu->creates == 0 &&
            r.receiver.Diagnostics().lastFailure.step == TextureStep::Offer && r.receiver.Diagnostics().adapter == kRender);
        r.receiver.Reset();
    }
    {
        // Even with a zero LUID the device must end up on the render adapter.
        FrameReceiverConfig config = Config(false);
        config.adapter = {};
        Run r(config, Offer(false, kRender));
        r.gpu->deviceAdapter = kAdapter;
        LUMAIDD_TEST_ASSERT(Is(r.Open(), ResourceFault::AdapterLuidMismatch, kInvalidData) &&
            r.receiver.Diagnostics().lastFailure.step == TextureStep::Device && r.gpu->openCalls == 0 && r.gpu->clears == 1);
        r.receiver.Reset();
    }
    return 0;
}

int GpuMode()
{
    const auto& warp = WarpObjects();
    LUMAIDD_TEST_ASSERT(warp.ok);
    for (const bool callerDevice : {false, true}) {
        FrameReceiverConfig config = Config(false, FrameMode::Gpu);
        config.device = callerDevice ? warp.caller.Get() : nullptr;
        Run r(config, Offer(false));
        r.gpu->ownDevice = warp.own.Get(); r.gpu->outputTexture = warp.texture.Get();
        ID3D11Device* const expected = callerDevice ? warp.caller.Get() : warp.own.Get();
        LUMAIDD_TEST_ASSERT(!r.receiver.Device() && !r.receiver.LatestGpuFrame().texture);
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.gpu->createExternal == config.device &&
            r.gpu->createTarget == kAdapter && r.receiver.Device() == expected && r.gpu->ok);
        LUMAIDD_TEST_ASSERT(!r.receiver.LatestGpuFrame().texture); // Nothing received in this generation yet.
        // GPU copy: no flush, no Map; the release orders the copy before the driver's next acquire.
        LUMAIDD_TEST_ASSERT(r.Consume().fault == ResourceFault::None && ipc::Matches(kFrame, r.completion) &&
            r.gpu->ops == "acrd" && r.gpu->ok);
        const auto view = r.receiver.LatestGpuFrame();
        LUMAIDD_TEST_ASSERT(view.texture == warp.texture.Get() && view.width == r.offer.width &&
            view.height == r.offer.height && view.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM);
        // Valid until the receiver is used again (an Idle Poll does not call the receiver).
        const auto again = r.receiver.LatestGpuFrame();
        LUMAIDD_TEST_ASSERT(again.texture == view.texture && again.width == view.width && r.receiver.Device() == expected);
        const FramePublication second{7, 11, 0, 33, 34};
        LUMAIDD_TEST_ASSERT(r.Consume(second).fault == ResourceFault::None && r.gpu->ops == "acrdacrd" &&
            r.receiver.LatestGpuFrame().texture == warp.texture.Get());
        // A failed next frame invalidates the previous one together with the generation.
        r.gpu->failure = TextureStep::Acquire; r.gpu->injected = WAIT_TIMEOUT;
        const FramePublication third{7, 12, 1, 35, 36};
        LUMAIDD_TEST_ASSERT(Is(r.Consume(third), ResourceFault::Synchronization, WAIT_TIMEOUT) &&
            !r.receiver.LatestGpuFrame().texture && !r.receiver.Device() && r.gpu->clears == 1 && r.gpu->ok);
        r.receiver.Reset();
        // Reset also ends the frame's validity.
        r.gpu->failure = TextureStep::None;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.Consume().fault == ResourceFault::None &&
            r.receiver.LatestGpuFrame().texture);
        r.receiver.Reset();
        LUMAIDD_TEST_ASSERT(!r.receiver.LatestGpuFrame().texture && !r.receiver.Device() && r.gpu->clears == 2 && r.gpu->ok);
    }
    {
        // The caller's device must live on the render adapter.
        FrameReceiverConfig config = Config(false, FrameMode::Gpu);
        config.device = warp.caller.Get();
        Run r(config, Offer(false));
        ++r.gpu->deviceAdapter.lowPart;
        LUMAIDD_TEST_ASSERT(Is(r.Open(), ResourceFault::AdapterLuidMismatch, kInvalidData) &&
            r.receiver.Diagnostics().lastFailure.step == TextureStep::Device && r.gpu->openCalls == 0 &&
            r.gpu->clears == 1 && !r.receiver.Device());
        r.receiver.Reset();
    }
    {
        // CPU mode ignores a configured device.
        FrameReceiverConfig config = Config(false);
        config.device = warp.caller.Get();
        Run r(config, Offer(false));
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.gpu->createExternal == nullptr && r.gpu->creates == 1);
        r.receiver.Reset();
    }
    // GPU-mode consume failures: a failed copy still releases; a post-release device loss drops the frame.
    for (const auto step : {TextureStep::Copy, TextureStep::Readback}) {
        Run r(Config(false, FrameMode::Gpu), Offer(false));
        r.gpu->outputTexture = warp.texture.Get();
        r.gpu->failure = step; r.gpu->injected = step == TextureStep::Copy ? E_FAIL : DXGI_ERROR_DEVICE_REMOVED;
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None);
        LUMAIDD_TEST_ASSERT(Is(r.Consume(), step == TextureStep::Copy ? ResourceFault::Readback : ResourceFault::DeviceLost,
            r.gpu->injected) && Unchanged(r.completion));
        LUMAIDD_TEST_ASSERT(r.gpu->ops == (step == TextureStep::Copy ? "acr" : "acrd") && r.gpu->successfulReleases == 1 &&
            r.receiver.Diagnostics().readbackFailures == 1 &&
            !r.receiver.LatestGpuFrame().texture && r.gpu->clears == 1 && r.gpu->ok);
        r.receiver.Reset();
    }
    return 0;
}

int ModeMismatch()
{
    const auto& warp = WarpObjects();
    LUMAIDD_TEST_ASSERT(warp.ok);
    for (const auto mode : {FrameMode::Cpu, FrameMode::Gpu}) {
        Run r(Config(false, mode), Offer(false));
        r.gpu->MakeImage();
        r.gpu->outputTexture = warp.texture.Get();
        LUMAIDD_TEST_ASSERT(r.Open().fault == ResourceFault::None && r.Consume().fault == ResourceFault::None);
        const auto cpu = r.receiver.LatestCpuFrame();
        const auto gpu = r.receiver.LatestGpuFrame();
        if (mode == FrameMode::Cpu) {
            LUMAIDD_TEST_ASSERT(!cpu.bytes.empty() && !gpu.texture && !gpu.width && !gpu.height && !gpu.dxgiFormat);
        } else {
            LUMAIDD_TEST_ASSERT(gpu.texture && cpu.bytes.empty() && !cpu.stride && !cpu.width && !cpu.height && !cpu.dxgiFormat);
        }
        r.receiver.Reset();
    }
    return 0;
}

// The real D3D backend with a caller-supplied WARP device: no GPU or driver needed.
int RealBackendCallerDevice()
{
    const auto& warp = WarpObjects();
    LUMAIDD_TEST_ASSERT(warp.ok);
    const ULONG before = References(warp.caller.Get());
    for (const bool sameAdapter : {true, false}) {
        FrameReceiverConfig config{};
        config.mode = FrameMode::Gpu;
        config.device = warp.caller.Get();
        auto offer = Offer(false, warp.luid);
        if (!sameAdapter) ++offer.adapter.lowPart;
        FrameReceiver receiver(config);
        const auto opened = receiver.Open(offer, {}, Clock::now() + 5s);
        const auto failure = receiver.Diagnostics().lastFailure;
        if (sameAdapter) {
            // No such named resource exists: the original OpenSharedResourceByName error for slot 0.
            LUMAIDD_TEST_ASSERT(opened.fault == ResourceFault::OpenByName && opened.detail != 0 &&
                failure.step == TextureStep::OpenByName && failure.slotIndex == 0);
        } else {
            LUMAIDD_TEST_ASSERT(Is(opened, ResourceFault::AdapterLuidMismatch, kInvalidData) &&
                failure.step == TextureStep::Device);
        }
        LUMAIDD_TEST_ASSERT(!receiver.Device() && References(warp.caller.Get()) == before);
        receiver.Reset();
        LUMAIDD_TEST_ASSERT(References(warp.caller.Get()) == before);
    }
    return 0;
}
} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(GoodReadback() == 0);
    LUMAIDD_TEST_ASSERT(OpenFailures() == 0);
    LUMAIDD_TEST_ASSERT(CommitProbes() == 0);
    LUMAIDD_TEST_ASSERT(Metadata() == 0);
    LUMAIDD_TEST_ASSERT(Publications() == 0);
    LUMAIDD_TEST_ASSERT(ConsumeFailures() == 0);
    LUMAIDD_TEST_ASSERT(AcquireWaits() == 0);
    LUMAIDD_TEST_ASSERT(Budgets() == 0);
    LUMAIDD_TEST_ASSERT(MapPolling() == 0);
    LUMAIDD_TEST_ASSERT(StopDuringMapWait() == 0);
    LUMAIDD_TEST_ASSERT(StopAbortIsNotFailure() == 0);
    for (const bool failUnlock : {false, true}) {
        unsigned lateCleanup{};
        LUMAIDD_TEST_ASSERT(RevokedGeneration(failUnlock, lateCleanup) == 0 && lateCleanup == 0);
    }
    unsigned destroyed{};
    LUMAIDD_TEST_ASSERT(ResetContract(destroyed) == 0 && destroyed == 2); // One Unmap and one Clear.
    LUMAIDD_TEST_ASSERT(ConfigSize() == 0);
    LUMAIDD_TEST_ASSERT(AdapterSelection() == 0);
    LUMAIDD_TEST_ASSERT(GpuMode() == 0);
    LUMAIDD_TEST_ASSERT(ModeMismatch() == 0);
    LUMAIDD_TEST_ASSERT(RealBackendCallerDevice() == 0);
    return 0;
}

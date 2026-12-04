// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#include "texture_backend.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <new>

namespace lumaidd::client::detail {
namespace {
using Microsoft::WRL::ComPtr;
using protocol::AdapterLuid;

HRESULT DeviceLuid(IDXGIDevice* device, AdapterLuid& luid, const TextureBudget& budget) noexcept
{
    HRESULT hr = budget.Check();
    ComPtr<IDXGIAdapter> adapter;
    if (hr == S_OK) hr = device->GetAdapter(adapter.GetAddressOf());
    if (hr != S_OK || (hr = budget.Check()) != S_OK) return hr;
    DXGI_ADAPTER_DESC desc{};
    hr = adapter->GetDesc(&desc);
    if (hr == S_OK) luid = {desc.AdapterLuid.LowPart, desc.AdapterLuid.HighPart};
    return hr;
}

class D3DTextureBackend final : public TextureBackend {
public:
    HRESULT CreateDevice(AdapterLuid target, ID3D11Device* external, AdapterLuid& actual,
                         const TextureBudget& budget) noexcept override
    {
        ComPtr<ID3D11Device> device;
        HRESULT hr = S_OK;
        if (external) {
            device = external; // AddRef; released by Clear.
            device->GetImmediateContext(m_context.GetAddressOf());
            hr = budget.Check();
        } else {
            // Enumerate exactly this adapter. Never fall back to WARP or the default adapter.
            ComPtr<IDXGIFactory4> factory;
            hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
            if (hr != S_OK || (hr = budget.Check()) != S_OK) return hr;
            ComPtr<IDXGIAdapter> adapter;
            const LUID luid{target.lowPart, target.highPart};
            hr = factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.GetAddressOf()));
            if (hr != S_OK || (hr = budget.Check()) != S_OK) return hr;
            hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, device.GetAddressOf(), nullptr, m_context.GetAddressOf());
            if (hr == S_OK) hr = budget.Check();
        }
        if (hr != S_OK) return hr;
        // OpenSharedResourceByName needs ID3D11Device1.
        hr = device.As(&m_device);
        if (hr != S_OK || (hr = budget.Check()) != S_OK) return hr;
        ComPtr<IDXGIDevice> dxgi;
        hr = device.As(&dxgi);
        return hr == S_OK ? DeviceLuid(dxgi.Get(), actual, budget) : hr;
    }

    HRESULT OpenByName(std::uint32_t slot, const protocol::ipc::ResourceName& name) noexcept override
    {
        // Cross-session visibility and read-only access (including subsequent mutex use)
        // are prerequisites of the driver. Never widen the requested access.
        const auto wide = protocol::ipc::WideResourceName(name);
        return m_device->OpenSharedResourceByName(wide.data(), DXGI_SHARED_RESOURCE_READ,
            IID_PPV_ARGS(m_slots[slot].GetAddressOf()));
    }

    HRESULT Describe(std::uint32_t slot, D3D11_TEXTURE2D_DESC& desc, AdapterLuid& luid,
                     const TextureBudget& budget) noexcept override
    {
        m_slots[slot]->GetDesc(&desc);
        HRESULT hr = budget.Check();
        ComPtr<IDXGIResource> resource;
        if (hr == S_OK) hr = m_slots[slot].As(&resource);
        if (hr != S_OK || (hr = budget.Check()) != S_OK) return hr;
        ComPtr<IDXGIDevice> dxgi;
        hr = resource->GetDevice(IID_PPV_ARGS(dxgi.GetAddressOf()));
        return hr == S_OK ? DeviceLuid(dxgi.Get(), luid, budget) : hr;
    }
    HRESULT QueryMutex(std::uint32_t slot) noexcept override { return m_slots[slot].As(&m_locks[slot]); }
    HRESULT CreateOutput(const D3D11_TEXTURE2D_DESC& desc) noexcept override
    {
        return m_device->CreateTexture2D(&desc, nullptr, m_output.GetAddressOf());
    }
    HRESULT Acquire(std::uint32_t slot, std::uint64_t key, DWORD ms) noexcept override
    {
        return m_locks[slot]->AcquireSync(key, ms);
    }
    HRESULT Copy(std::uint32_t slot, bool flush) noexcept override
    {
        // CopyResource is void and asynchronous. Descriptors were checked for full-copy
        // compatibility. Submit here; the caller checks DeviceStatus afterwards.
        m_context->CopyResource(m_output.Get(), m_slots[slot].Get());
        if (flush) m_context->Flush();
        return S_OK;
    }
    HRESULT TryMap(D3D11_MAPPED_SUBRESOURCE& mapped) noexcept override
    {
        return m_context->Map(m_output.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    }
    HRESULT Release(std::uint32_t slot, std::uint64_t key) noexcept override
    {
        return m_locks[slot]->ReleaseSync(key);
    }
    HRESULT DeviceStatus() noexcept override { return m_device->GetDeviceRemovedReason(); }
    void Unmap() noexcept override { m_context->Unmap(m_output.Get(), 0); }
    void Clear() noexcept override
    {
        m_output.Reset();
        for (auto& lock : m_locks) lock.Reset();
        for (auto& slot : m_slots) slot.Reset();
        m_context.Reset();
        m_device.Reset();
    }
    ID3D11Device* Device() const noexcept override { return m_device.Get(); }
    ID3D11Texture2D* Output() const noexcept override { return m_output.Get(); }
private:
    ComPtr<ID3D11Device1> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    std::array<ComPtr<ID3D11Texture2D>, protocol::kSharedTextureSlotCount> m_slots;
    std::array<ComPtr<IDXGIKeyedMutex>, protocol::kSharedTextureSlotCount> m_locks;
    ComPtr<ID3D11Texture2D> m_output;
};
} // namespace
std::unique_ptr<TextureBackend> MakeTextureBackend() noexcept
{
    return std::unique_ptr<TextureBackend>(new (std::nothrow) D3DTextureBackend);
}
} // namespace lumaidd::client::detail

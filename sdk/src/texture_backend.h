// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#pragma once

#include "lumaidd/client/frame_client.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_1.h>

#include <chrono>
#include <memory>

namespace lumaidd::client::detail {
// Returned by TextureBudget::Check only when the stop token fired. A deadline expiry is
// WAIT_TIMEOUT instead; only callers that call Check themselves may use this to tell them apart.
inline constexpr HRESULT kBudgetStopped = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);

struct TextureBudget {
    std::stop_token stop;
    Deadline end;
    static Deadline now() noexcept { return std::chrono::steady_clock::now(); }
    HRESULT Check() const noexcept {
        if (stop.stop_requested()) return kBudgetStopped;
        return now() < end ? S_OK : static_cast<HRESULT>(WAIT_TIMEOUT);
    }
};

// Private device boundary. Exactly S_OK means success, including for mutex operations.
// Only Acquire requests a GPU wait, with the caller's finite timeout. D3D/COM calls
// themselves are synchronous driver entry points, not preemptible by a stop_token.
class TextureBackend {
public:
    virtual ~TextureBackend() = default;
    // With 'external' (borrowed, AddRef'd here) use that device; otherwise create a device on
    // the adapter 'adapter'. 'actual' receives the LUID of the adapter the device lives on.
    virtual HRESULT CreateDevice(protocol::AdapterLuid adapter, ID3D11Device* external,
                                 protocol::AdapterLuid& actual, const TextureBudget&) noexcept = 0;
    virtual HRESULT OpenByName(std::uint32_t slot, const protocol::ipc::ResourceName&) noexcept = 0;
    virtual HRESULT Describe(std::uint32_t slot, D3D11_TEXTURE2D_DESC&, protocol::AdapterLuid&,
                             const TextureBudget&) noexcept = 0;
    virtual HRESULT QueryMutex(std::uint32_t slot) noexcept = 0;
    // The local copy target: a CPU staging texture or a GPU output texture.
    virtual HRESULT CreateOutput(const D3D11_TEXTURE2D_DESC&) noexcept = 0;
    virtual HRESULT Acquire(std::uint32_t slot, std::uint64_t key, DWORD ms) noexcept = 0;
    // Submit the copy only. Keep its result distinct from the subsequent DeviceStatus query.
    virtual HRESULT Copy(std::uint32_t slot, bool flush) noexcept = 0;
    virtual HRESULT TryMap(D3D11_MAPPED_SUBRESOURCE&) noexcept = 0;
    virtual HRESULT Release(std::uint32_t slot, std::uint64_t key) noexcept = 0;
    virtual HRESULT DeviceStatus() noexcept = 0;
    virtual void Unmap() noexcept = 0;
    virtual void Clear() noexcept = 0;
    // Borrowed; null if not created yet or after Clear.
    virtual ID3D11Device* Device() const noexcept = 0;
    virtual ID3D11Texture2D* Output() const noexcept = 0;
};
std::unique_ptr<TextureBackend> MakeTextureBackend() noexcept;
} // namespace lumaidd::client::detail

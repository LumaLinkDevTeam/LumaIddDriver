// SPDX-License-Identifier: MS-PL
#pragma once

#include <cstddef>
#include <cstdint>

namespace lumaidd::protocol {

// Pure data shared by the driver and any client. These structures are not wire
// images: the pipe protocol serializes every field explicitly and never sends
// process-local HANDLE values or COM pointers. See docs/protocol.md.

// Frame protocol versions this build implements, negotiated in Hello/Welcome.
inline constexpr std::uint16_t kProtocolVersionMin = 1;
inline constexpr std::uint16_t kProtocolVersionMax = 1;

// Capability bits announced by the driver in Welcome. Version 1 defines none;
// clients must ignore bits they do not know.
inline constexpr std::uint32_t kDriverCapabilitiesV1 = 0;

// Largest width or height of a mode, in pixels (the D3D11 texture limit).
inline constexpr std::uint32_t kMaxModeDimension = 16384;

constexpr bool IsValidModeSize(std::uint32_t width, std::uint32_t height) noexcept
{
    return width != 0 && height != 0 && width <= kMaxModeDimension && height <= kMaxModeDimension;
}

// One pending publication, one client-held frame and one writer can coexist.
// If a client retains more slots, frame delivery is skipped instead of growing
// the pool or overwriting a texture that is still readable by that client.
inline constexpr std::size_t kSharedTextureSlotCount = 3;

// There is exactly one pending publication. Publishing a newer frame retires
// an unpublished older frame; a frame already acquired by a client is immune.
inline constexpr std::size_t kFramePublicationQueueCapacity = 1;

struct AdapterLuid {
    std::uint32_t lowPart = 0;
    std::int32_t highPart = 0;

    friend constexpr bool operator==(const AdapterLuid&, const AdapterLuid&) noexcept = default;
};

struct SharedTextureSlotMetadata {
    std::uint32_t slotIndex = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // Numeric DXGI_FORMAT value, kept as an integer so this header needs no D3D.
    std::uint32_t dxgiFormat = 0;
    AdapterLuid adapter{};
    std::uint64_t generation = 0;
};

struct FramePublication {
    std::uint64_t generation = 0;
    std::uint64_t frameNumber = 0;
    std::uint32_t slotIndex = 0;
    // The consumer acquires with acquireKey and releases with releaseKey.
    // Both keys are unique within this resource generation.
    std::uint64_t acquireKey = 0;
    std::uint64_t releaseKey = 0;
};

struct FrameCompletion {
    std::uint64_t generation = 0;
    std::uint64_t frameNumber = 0;
    std::uint32_t slotIndex = 0;
};

} // namespace lumaidd::protocol

// SPDX-License-Identifier: MS-PL
#pragma once

#include "frame_contract.h"

#include <array>
#include <iterator>
#include <span>
#include <string_view>

namespace lumaidd::protocol::ipc {

// One Frame Pipe per device: this prefix followed by the encoded PnP instance
// ID of the device (see MakePipeName). The name carries no protocol version;
// versions are negotiated in Hello/Welcome.
inline constexpr wchar_t kPipePrefix[] = LR"(\\.\pipe\LumaIddDriver.Frames.)";
// PnP MAX_DEVICE_ID_LEN includes the NUL. Preserve the entire instance ID,
// not a model identifier, connector index, truncated suffix or render LUID.
inline constexpr std::size_t kMaxInstanceBytes = 199;
struct InstanceId {
    std::uint16_t size{};
    std::array<char, kMaxInstanceBytes> text{};
    friend constexpr bool operator==(const InstanceId&, const InstanceId&) noexcept = default;
};
using PipeName = std::array<wchar_t, std::size(kPipePrefix) + kMaxInstanceBytes>;
static_assert(PipeName{}.size() <= 256);
bool SetInstanceId(std::wstring_view text, InstanceId& id) noexcept;
bool MakePipeName(const InstanceId& id, PipeName& name) noexcept;

// Fixed ASCII schema, no transmitted NUL or path supplied to a general file
// opener: prefix + 16 hex generation + '.' + 32 hex random + '.' + slot digit.
inline constexpr std::string_view kNamePrefix = "Global\\LumaIddDriver.Frame.";
using GenerationRandom = std::array<std::uint8_t, 16>;
inline constexpr std::size_t kNameBytes = kNamePrefix.size() + 16 + 1 + 32 + 1 + 1;
using ResourceName = std::array<char, kNameBytes>;
ResourceName MakeResourceName(std::uint64_t generation, const GenerationRandom& random, std::uint32_t slot) noexcept;
std::array<wchar_t, kNameBytes + 1> WideResourceName(const ResourceName& name) noexcept;

// One message per packet. Big-endian header: u32 magic 'LIDD', u16 version,
// u16 type, u32 payload size. Hello and Welcome always use header version 1
// and a layout that never changes, so any client and driver can negotiate.
// Every later message uses the negotiated version.
//   Hello:   u16 min version, u16 max version, u32 client capabilities,
//            u16 length and exact canonical instance bytes.
//   Welcome: u16 selected version (0 = no common version, the driver then
//            closes the pipe), u16 driver min, u16 driver max, u32 driver
//            capabilities, u16 length and exact canonical instance bytes.
// Resources (the largest payload): common metadata, then (u32 index, name)
// for every slot. The driver creates NO handles in the client process. The
// client releases the resource interfaces it opened; after the driver closes
// its handles/references, only clients still holding old resources retain them.
inline constexpr std::uint16_t kHandshakeVersion = 1;
inline constexpr std::size_t kHeaderBytes = 12;
inline constexpr std::size_t kHelloFixedBytes = 2 + 2 + 4 + 2;
inline constexpr std::size_t kWelcomeFixedBytes = 2 + 2 + 2 + 4 + 2;
inline constexpr std::size_t kResourcesBytes = 28 + (4 + kNameBytes) * kSharedTextureSlotCount;
inline constexpr std::size_t kMaxBytes = kHeaderBytes + kResourcesBytes;
static_assert(kResourcesBytes >= kWelcomeFixedBytes + kMaxInstanceBytes && kResourcesBytes >= 36);
enum class Type : std::uint16_t { Hello = 1, Welcome, Resources, Ready, Frame, Complete };

struct Hello {
    std::uint16_t minVersion{};
    std::uint16_t maxVersion{};
    std::uint32_t capabilities{};
};
struct Welcome {
    std::uint16_t selectedVersion{}; // 0: no common version.
    std::uint16_t minVersion{};
    std::uint16_t maxVersion{};
    std::uint32_t capabilities{};
};
struct Resources {
    std::uint64_t generation{};
    std::uint32_t width{}, height{}, format{};
    AdapterLuid adapter{};
    std::array<ResourceName, kSharedTextureSlotCount> names{};
};
struct Message {
    Type type{};
    // Header version. Encode sets kHandshakeVersion for Hello/Welcome; for
    // other messages the caller sets the negotiated version.
    std::uint16_t version{};
    InstanceId instance{};
    Hello hello{};
    Welcome welcome{};
    Resources resources{};
    std::uint64_t readyGeneration{};
    FramePublication frame{};
    FrameCompletion complete{};
};
struct Packet {
    std::array<std::uint8_t, kMaxBytes> bytes{};
    std::size_t size{};
};

// The highest version in both ranges, or 0 if they do not overlap.
std::uint16_t SelectVersion(std::uint16_t clientMin, std::uint16_t clientMax) noexcept;

bool Encode(const Message& message, Packet& packet) noexcept;
bool Decode(std::span<const std::uint8_t> bytes, Message& message) noexcept;
bool Matches(const FramePublication& held, const FrameCompletion& completion) noexcept;

} // namespace lumaidd::protocol::ipc

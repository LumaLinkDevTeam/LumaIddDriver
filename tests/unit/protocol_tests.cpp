// SPDX-License-Identifier: MS-PL
// Frame Pipe encoder and decoder (protocol/src/pipe_protocol.cpp), see docs/protocol.md.

#include "lumaidd/protocol/pipe_protocol.h"
#include "test_assert.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <tuple>

namespace {
namespace protocol = lumaidd::protocol;
namespace ipc = lumaidd::protocol::ipc;
using ipc::Message;
using ipc::Packet;
using ipc::Type;

constexpr std::wstring_view kInstance = LR"(SWD\LumaIddDriver\VirtualDisplay)";
constexpr ipc::GenerationRandom kNonce{0xf1, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                                       0x98, 0x76, 0x54, 0x32, 0x10, 0x20, 0x30, 0x40};

std::span<const std::uint8_t> Bytes(const Packet& packet)
{
    return {packet.bytes.data(), packet.size};
}

// Encode, decode and encode again must give identical bytes.
bool RoundTrip(const Message& original, Message& decoded)
{
    Packet a, b;
    decoded = {};
    return ipc::Encode(original, a) && ipc::Decode(Bytes(a), decoded) && decoded.type == original.type &&
        ipc::Encode(decoded, b) && a.size == b.size && std::equal(a.bytes.begin(), a.bytes.begin() + a.size, b.bytes.begin());
}

Message MakeHello()
{
    Message m{Type::Hello};
    m.hello = {protocol::kProtocolVersionMin, protocol::kProtocolVersionMax, 0};
    ipc::SetInstanceId(kInstance, m.instance);
    return m;
}

Message MakeWelcome()
{
    Message m{Type::Welcome};
    m.welcome = {protocol::kProtocolVersionMax, protocol::kProtocolVersionMin, protocol::kProtocolVersionMax,
                 protocol::kDriverCapabilitiesV1};
    ipc::SetInstanceId(kInstance, m.instance);
    return m;
}

Message MakeResources()
{
    Message m{Type::Resources};
    m.version = protocol::kProtocolVersionMax;
    m.resources.generation = 11;
    m.resources.width = 2420;
    m.resources.height = 1668;
    m.resources.format = 87;
    m.resources.adapter = {234, -2};
    for (std::uint32_t i = 0; i < m.resources.names.size(); ++i)
        m.resources.names[i] = ipc::MakeResourceName(11, kNonce, i);
    return m;
}

Message MakeFrame()
{
    Message m{Type::Frame};
    m.version = protocol::kProtocolVersionMax;
    m.frame = {11, 0x0102030405060708ULL, 1, 22, 23};
    return m;
}

Message MakeComplete()
{
    Message m{Type::Complete};
    m.version = protocol::kProtocolVersionMax;
    m.complete = {11, 0x0102030405060708ULL, 1};
    return m;
}

bool RejectsEveryTruncation(const Packet& packet)
{
    Message decoded;
    for (std::size_t cut = 0; cut < packet.size; ++cut)
        if (ipc::Decode({packet.bytes.data(), cut}, decoded)) return false;
    return true;
}

int TestEveryMessageRoundTrips()
{
    Message decoded;
    const Message hello = MakeHello();
    LUMAIDD_TEST_ASSERT(RoundTrip(hello, decoded));
    LUMAIDD_TEST_ASSERT(decoded.version == ipc::kHandshakeVersion && decoded.instance == hello.instance);
    LUMAIDD_TEST_ASSERT(decoded.hello.minVersion == hello.hello.minVersion &&
                        decoded.hello.maxVersion == hello.hello.maxVersion &&
                        decoded.hello.capabilities == hello.hello.capabilities);

    const Message welcome = MakeWelcome();
    LUMAIDD_TEST_ASSERT(RoundTrip(welcome, decoded));
    LUMAIDD_TEST_ASSERT(decoded.version == ipc::kHandshakeVersion && decoded.instance == welcome.instance);
    LUMAIDD_TEST_ASSERT(decoded.welcome.selectedVersion == welcome.welcome.selectedVersion &&
                        decoded.welcome.minVersion == welcome.welcome.minVersion &&
                        decoded.welcome.maxVersion == welcome.welcome.maxVersion &&
                        decoded.welcome.capabilities == welcome.welcome.capabilities);

    const Message resources = MakeResources();
    LUMAIDD_TEST_ASSERT(RoundTrip(resources, decoded));
    LUMAIDD_TEST_ASSERT(decoded.version == resources.version);
    LUMAIDD_TEST_ASSERT(decoded.resources.generation == 11 && decoded.resources.width == 2420 &&
                        decoded.resources.height == 1668 && decoded.resources.format == 87);
    LUMAIDD_TEST_ASSERT(decoded.resources.adapter == resources.resources.adapter);
    LUMAIDD_TEST_ASSERT(decoded.resources.names == resources.resources.names);

    Message ready{Type::Ready};
    ready.version = protocol::kProtocolVersionMax;
    ready.readyGeneration = 11;
    LUMAIDD_TEST_ASSERT(RoundTrip(ready, decoded) && decoded.readyGeneration == 11);

    const Message frame = MakeFrame();
    LUMAIDD_TEST_ASSERT(RoundTrip(frame, decoded));
    LUMAIDD_TEST_ASSERT(decoded.frame.generation == 11 && decoded.frame.frameNumber == frame.frame.frameNumber &&
                        decoded.frame.slotIndex == 1 && decoded.frame.acquireKey == 22 &&
                        decoded.frame.releaseKey == 23);

    const Message complete = MakeComplete();
    LUMAIDD_TEST_ASSERT(RoundTrip(complete, decoded));
    LUMAIDD_TEST_ASSERT(decoded.complete.generation == 11 &&
                        decoded.complete.frameNumber == complete.complete.frameNumber &&
                        decoded.complete.slotIndex == 1);
    return 0;
}

int TestPayloadSizesMatchDocumentation()
{
    // docs/protocol.md: Hello 10 + n, Welcome 12 + n, Resources 274, Ready 8, Frame 36, Complete 20.
    static_assert(ipc::kHeaderBytes == 12 && ipc::kResourcesBytes == 274 && ipc::kMaxBytes == 286);
    static_assert(ipc::kNameBytes == 78);
    Packet packet;
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeHello(), packet) && packet.size == 12 + 10 + kInstance.size());
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeWelcome(), packet) && packet.size == 12 + 12 + kInstance.size());
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeResources(), packet) && packet.size == ipc::kMaxBytes);
    LUMAIDD_TEST_ASSERT(RejectsEveryTruncation(packet));
    Message ready{Type::Ready};
    ready.version = protocol::kProtocolVersionMax;
    ready.readyGeneration = 1;
    LUMAIDD_TEST_ASSERT(ipc::Encode(ready, packet) && packet.size == 12 + 8);
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeFrame(), packet) && packet.size == 12 + 36);
    LUMAIDD_TEST_ASSERT(RejectsEveryTruncation(packet));
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeComplete(), packet) && packet.size == 12 + 20);
    return 0;
}

int TestHeaderCorruptionIsRejected()
{
    Packet packet;
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeComplete(), packet));
    constexpr std::array<std::uint8_t, 32> golden{
        'L', 'I', 'D', 'D', 0, 1, 0, 6, 0, 0, 0, 20,
        0, 0, 0, 0, 0, 0, 0, 11, 1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 1};
    static_assert(protocol::kProtocolVersionMax == 1, "golden header carries version 1");
    LUMAIDD_TEST_ASSERT(packet.size == golden.size() && std::equal(golden.begin(), golden.end(), packet.bytes.begin()));
    Message decoded;
    LUMAIDD_TEST_ASSERT(ipc::Decode(golden, decoded));
    LUMAIDD_TEST_ASSERT(RejectsEveryTruncation(packet));
    for (const std::size_t i : {0u, 5u, 7u, 8u, 11u, 31u}) { // magic/version/type/length/length/slot
        auto bad = golden;
        bad[i] = 0xff;
        LUMAIDD_TEST_ASSERT(!ipc::Decode(bad, decoded));
    }
    for (std::size_t i = 0; i < 4; ++i) { // Every magic byte.
        auto bad = golden;
        bad[i] ^= 0x20;
        LUMAIDD_TEST_ASSERT(!ipc::Decode(bad, decoded));
    }
    for (const std::uint16_t version : {std::uint16_t{0}, static_cast<std::uint16_t>(protocol::kProtocolVersionMax + 1)}) {
        auto bad = golden;
        bad[4] = static_cast<std::uint8_t>(version >> 8);
        bad[5] = static_cast<std::uint8_t>(version);
        LUMAIDD_TEST_ASSERT(!ipc::Decode(bad, decoded));
    }
    for (const std::uint8_t type : {std::uint8_t{0}, std::uint8_t{7}}) { // Not a message type.
        auto bad = golden;
        bad[7] = type;
        LUMAIDD_TEST_ASSERT(!ipc::Decode(bad, decoded));
    }
    // One byte more than the header announces, and more than any message may be.
    std::array<std::uint8_t, 33> longer{};
    std::copy(golden.begin(), golden.end(), longer.begin());
    LUMAIDD_TEST_ASSERT(!ipc::Decode(longer, decoded));
    std::array<std::uint8_t, ipc::kMaxBytes + 1> oversized{};
    std::copy(golden.begin(), golden.end(), oversized.begin());
    LUMAIDD_TEST_ASSERT(!ipc::Decode(oversized, decoded));
    // Zero generation/frame number in an otherwise valid Complete.
    auto zero = golden;
    zero[19] = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Decode(zero, decoded));
    // Encode refuses versions outside the implemented range.
    for (const std::uint16_t version : {std::uint16_t{0}, static_cast<std::uint16_t>(protocol::kProtocolVersionMax + 1)}) {
        Message complete = MakeComplete();
        complete.version = version;
        LUMAIDD_TEST_ASSERT(!ipc::Encode(complete, packet) && packet.size == 0);
    }
    return 0;
}

int TestPayloadSizeMustMatchType()
{
    Packet ready;
    Message readyMessage{Type::Ready};
    readyMessage.version = protocol::kProtocolVersionMax;
    readyMessage.readyGeneration = 11;
    LUMAIDD_TEST_ASSERT(ipc::Encode(readyMessage, ready));
    Message decoded;
    // An 8-byte Ready payload relabeled as each other fixed-size type.
    for (const Type type : {Type::Resources, Type::Frame, Type::Complete}) {
        auto bad = ready;
        bad.bytes[7] = static_cast<std::uint8_t>(type);
        LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(bad), decoded));
    }
    // A Complete whose header and actual payload are both 4 bytes longer.
    Packet complete;
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeComplete(), complete));
    Packet padded = complete;
    padded.bytes[11] = static_cast<std::uint8_t>(padded.bytes[11] + 4);
    padded.size += 4;
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(padded), decoded));
    // A Frame payload labeled Complete (36 bytes is not 20).
    Packet frame;
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeFrame(), frame));
    frame.bytes[7] = static_cast<std::uint8_t>(Type::Complete);
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(frame), decoded));
    // Hello whose instance length disagrees with the payload size.
    Packet hello;
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeHello(), hello));
    constexpr std::size_t lengthLow = ipc::kHeaderBytes + ipc::kHelloFixedBytes - 1;
    for (const std::uint8_t length : {std::uint8_t{0}, std::uint8_t{1}, static_cast<std::uint8_t>(kInstance.size() - 1),
                                      static_cast<std::uint8_t>(kInstance.size() + 1), std::uint8_t{200}, std::uint8_t{255}}) {
        auto bad = hello;
        bad.bytes[lengthLow] = length;
        LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(bad), decoded));
    }
    // A Hello payload relabeled Welcome is two bytes short for its instance.
    auto relabeled = hello;
    relabeled.bytes[7] = static_cast<std::uint8_t>(Type::Welcome);
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(relabeled), decoded));
    return 0;
}

int TestInstanceIdValidation()
{
    ipc::InstanceId id;
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(kInstance, id));
    LUMAIDD_TEST_ASSERT(std::string_view(id.text.data(), id.size) == R"(SWD\LUMAIDDDRIVER\VIRTUALDISPLAY)");
    ipc::InstanceId lower;
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(LR"(swd\lumaidddriver\virtualdisplay)", lower) && lower == id);
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(LR"(SWD\DEVGEN\{01234567-89AB-4CDE-8FED-0123456789A1})", id));
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(LR"(A\B&C.D_E-F\0)", id));

    const std::wstring embeddedNul(L"SWD\\LUMA\0IDD\\X", 14);
    LUMAIDD_TEST_ASSERT(embeddedNul.size() == 14);
    const std::wstring rejected[]{
        embeddedNul,
        LR"(SWD\LumaIddDriver\Virtual!)",  // '!' is the pipe-name encoding of '\'.
        LR"(SWD\LumaIddDriver\Virtual~)",  // '~' is the pipe-name encoding of '.'.
        LR"(SWD\LumaIddDriver\Virtual Display)",
        LR"(SWD\LumaIddDriver\Virtual/Display)",
        LR"(SWD\LumaIddDriver\Virtual:)",
        L"SWD\\LumaIddDriver\\Café",  // Not ASCII.
        L"",
        LR"(SWD)",
        LR"(SWD\LumaIddDriver)",                // One separator.
        LR"(SWD\LumaIddDriver\Virtual\Display)", // Three separators.
        LR"(\LumaIddDriver\VirtualDisplay)",    // Empty first part.
        LR"(SWD\\VirtualDisplay)",              // Empty middle part.
        LR"(SWD\LumaIddDriver\)",               // Empty last part.
    };
    for (const auto& text : rejected) {
        id.size = 5;
        LUMAIDD_TEST_ASSERT(!ipc::SetInstanceId(text, id));
        LUMAIDD_TEST_ASSERT(id == ipc::InstanceId{}); // Cleared on failure.
    }

    std::wstring longest = LR"(SWD\LumaIddDriver\)";
    longest.resize(ipc::kMaxInstanceBytes, L'A');
    Message hello = MakeHello();
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(longest, hello.instance) && hello.instance.size == 199);
    Message decoded;
    LUMAIDD_TEST_ASSERT(RoundTrip(hello, decoded) && decoded.instance == hello.instance);
    longest += L'A';
    LUMAIDD_TEST_ASSERT(!ipc::SetInstanceId(longest, id));

    // Encode does not trust a hand-built identity either.
    Message forged = MakeHello();
    forged.instance.text[5] = 'u'; // Not canonical upper case.
    Packet packet;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(forged, packet));
    forged = MakeHello();
    forged.instance = {};
    LUMAIDD_TEST_ASSERT(!ipc::Encode(forged, packet));

    // And Decode rejects a corrupted identity on the wire.
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeWelcome(), packet));
    const std::size_t idStart = ipc::kHeaderBytes + ipc::kWelcomeFixedBytes;
    // Embedded NUL, lower case, illegal character, third separator, empty part, leading separator.
    struct Corruption {
        std::size_t offset;
        std::uint8_t value;
    };
    constexpr Corruption corruptions[]{{2, 0}, {2, 'd'}, {2, '!'}, {5, '\\'}, {4, '\\'}, {0, '\\'}};
    for (const auto& [offset, value] : corruptions) {
        auto bad = packet;
        bad.bytes[idStart + offset] = value;
        LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(bad), decoded));
    }
    // A length above 199, with a payload that actually has that many bytes.
    Message big = MakeHello();
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(longest.substr(0, ipc::kMaxInstanceBytes), big.instance));
    LUMAIDD_TEST_ASSERT(ipc::Encode(big, packet));
    std::array<std::uint8_t, ipc::kMaxBytes> grown{};
    std::copy(packet.bytes.begin(), packet.bytes.begin() + packet.size, grown.begin());
    grown[packet.size] = 'A';
    const std::size_t grownSize = packet.size + 1;
    grown[11] = static_cast<std::uint8_t>(grown[11] + 1);
    grown[ipc::kHeaderBytes + ipc::kHelloFixedBytes - 1] = 200;
    LUMAIDD_TEST_ASSERT(!ipc::Decode({grown.data(), grownSize}, decoded));
    return 0;
}

int TestResourceNamesAreValidated()
{
    const auto wide = ipc::WideResourceName(ipc::MakeResourceName(11, kNonce, 1));
    LUMAIDD_TEST_ASSERT(std::wstring_view(wide.data()) ==
        LR"(Global\LumaIddDriver.Frame.000000000000000b.f123456789abcdef9876543210203040.1)");
    LUMAIDD_TEST_ASSERT(wide.back() == L'\0');

    Packet packet;
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeResources(), packet));
    Message decoded;
    LUMAIDD_TEST_ASSERT(ipc::Decode(Bytes(packet), decoded));
    constexpr std::size_t firstSlot = ipc::kHeaderBytes + 28;
    constexpr std::size_t firstName = firstSlot + 4;
    constexpr std::size_t slotBytes = 4 + ipc::kNameBytes;
    // Namespace, generation, separator, random string, slot digit.
    for (const std::size_t offset : {std::size_t{0}, std::size_t{7}, ipc::kNamePrefix.size(), ipc::kNamePrefix.size() + 15,
                                     ipc::kNamePrefix.size() + 16, ipc::kNamePrefix.size() + 17,
                                     ipc::kNamePrefix.size() + 48, ipc::kNameBytes - 1}) {
        for (const std::uint8_t value : {std::uint8_t{0}, std::uint8_t{'#'}, std::uint8_t{'\\'}}) {
            for (std::size_t slot = 0; slot < protocol::kSharedTextureSlotCount; ++slot) {
                auto bad = packet;
                bad.bytes[firstName + slot * slotBytes + offset] = value;
                LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(bad), decoded));
            }
        }
    }
    // Upper-case hex ('F' for 'f', same value) is not the canonical spelling.
    for (std::size_t slot = 0; slot < protocol::kSharedTextureSlotCount; ++slot) {
        auto upper = packet;
        upper.bytes[firstName + slot * slotBytes + ipc::kNamePrefix.size() + 17] = 'F';
        LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(upper), decoded));
    }
    // Slot digit of slot 1 written as slot 2's digit.
    auto digit = packet;
    digit.bytes[firstName + slotBytes + ipc::kNameBytes - 1] = '2';
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(digit), decoded));

    // Missing or out-of-order slot indexes.
    auto missing = packet;
    missing.bytes[firstSlot + 3] = 2;
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(missing), decoded));
    auto outOfRange = packet;
    outOfRange.bytes[firstSlot + 2 * slotBytes + 3] = 3;
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(outOfRange), decoded));
    auto swapped = packet; // Entries for slots 1 and 2 exchanged, names included.
    std::swap_ranges(swapped.bytes.begin() + firstSlot + slotBytes, swapped.bytes.begin() + firstSlot + 2 * slotBytes,
                     swapped.bytes.begin() + firstSlot + 2 * slotBytes);
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(swapped), decoded));
    auto highIndex = packet; // Index in the high byte only.
    highIndex.bytes[firstSlot] = 1;
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(highIndex), decoded));

    // Mixed offers and aliases on the encode side.
    Message mixed = MakeResources();
    mixed.resources.names[2] = ipc::MakeResourceName(10, kNonce, 2); // Other generation.
    LUMAIDD_TEST_ASSERT(!ipc::Encode(mixed, packet));
    mixed = MakeResources();
    mixed.resources.names[2] = ipc::MakeResourceName(11, {}, 2); // Other random string.
    LUMAIDD_TEST_ASSERT(!ipc::Encode(mixed, packet));
    mixed = MakeResources();
    mixed.resources.names[2] = mixed.resources.names[1]; // Alias of slot 1.
    LUMAIDD_TEST_ASSERT(!ipc::Encode(mixed, packet));
    mixed = MakeResources();
    mixed.resources.names[0] = ipc::MakeResourceName(12, kNonce, 0); // Names of another generation.
    mixed.resources.names[1] = ipc::MakeResourceName(12, kNonce, 1);
    mixed.resources.names[2] = ipc::MakeResourceName(12, kNonce, 2);
    LUMAIDD_TEST_ASSERT(!ipc::Encode(mixed, packet));
    return 0;
}

int TestResourcesSizeGenerationAndFormat()
{
    struct Size {
        std::uint32_t width, height;
        bool ok;
    };
    constexpr Size sizes[]{{1, 1, true}, {16384, 16384, true}, {16384, 1, true}, {1, 16384, true},
        {2421, 1667, true}, {1920, 1080, true}, {0, 1668, false}, {2420, 0, false}, {0, 0, false},
        {16385, 1668, false}, {2420, 16385, false}, {0xffffffffu, 1, false}};
    for (const auto& s : sizes) {
        Message sized = MakeResources();
        sized.resources.width = s.width;
        sized.resources.height = s.height;
        Packet out;
        Message back;
        LUMAIDD_TEST_ASSERT(ipc::Encode(sized, out) == s.ok);
        LUMAIDD_TEST_ASSERT(!s.ok || (ipc::Decode(Bytes(out), back) && back.resources.width == s.width &&
                                      back.resources.height == s.height));
    }
    // The same limits on the decode side: patch width / height in a valid packet.
    Packet packet;
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeResources(), packet));
    constexpr std::size_t widthAt = ipc::kHeaderBytes + 8;
    constexpr std::size_t heightAt = widthAt + 4;
    const auto put = [](Packet& p, std::size_t at, std::uint32_t value) {
        for (std::size_t i = 0; i < 4; ++i) p.bytes[at + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
    };
    Message decoded;
    for (const auto& [at, value, ok] : {std::tuple{widthAt, 0u, false}, std::tuple{widthAt, 16385u, false},
                                        std::tuple{heightAt, 0u, false}, std::tuple{heightAt, 16385u, false},
                                        std::tuple{widthAt, 16384u, true}, std::tuple{heightAt, 1u, true}}) {
        auto patched = packet;
        put(patched, at, value);
        LUMAIDD_TEST_ASSERT(ipc::Decode(Bytes(patched), decoded) == ok);
    }

    // Generation 0 is rejected even with names that are consistent with it.
    Message zero = MakeResources();
    zero.resources.generation = 0;
    for (std::uint32_t i = 0; i < zero.resources.names.size(); ++i)
        zero.resources.names[i] = ipc::MakeResourceName(0, kNonce, i);
    LUMAIDD_TEST_ASSERT(!ipc::Encode(zero, packet));
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeResources(), packet));
    auto zeroGeneration = packet;
    for (std::size_t i = 0; i < 8; ++i) zeroGeneration.bytes[ipc::kHeaderBytes + i] = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(zeroGeneration), decoded));
    // A wire generation that differs from the names.
    auto otherGeneration = packet;
    otherGeneration.bytes[ipc::kHeaderBytes + 7] = 12;
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(otherGeneration), decoded));
    // Format 0 (DXGI_FORMAT_UNKNOWN).
    Message noFormat = MakeResources();
    noFormat.resources.format = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(noFormat, packet));
    // The negative LUID high part survives as two's complement.
    Message luid = MakeResources();
    luid.resources.adapter = {0xffffffffu, -1};
    LUMAIDD_TEST_ASSERT(RoundTrip(luid, decoded) && decoded.resources.adapter == luid.resources.adapter);
    return 0;
}

int TestFrameReadyCompleteValidation()
{
    Packet packet;
    Message ready{Type::Ready};
    ready.version = protocol::kProtocolVersionMax;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(ready, packet)); // Generation 0.

    Message frame = MakeFrame();
    frame.frame.releaseKey = frame.frame.acquireKey;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(frame, packet));
    frame = MakeFrame();
    frame.frame.slotIndex = protocol::kSharedTextureSlotCount;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(frame, packet));
    frame = MakeFrame();
    frame.frame.frameNumber = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(frame, packet));
    frame = MakeFrame();
    frame.frame.acquireKey = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(frame, packet));
    frame = MakeFrame();
    frame.frame.releaseKey = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(frame, packet));
    frame = MakeFrame();
    frame.frame.generation = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(frame, packet));

    Message complete = MakeComplete();
    complete.complete.slotIndex = protocol::kSharedTextureSlotCount;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(complete, packet));

    const auto held = MakeFrame().frame;
    auto c = MakeComplete().complete;
    LUMAIDD_TEST_ASSERT(ipc::Matches(held, c));
    --c.generation;
    LUMAIDD_TEST_ASSERT(!ipc::Matches(held, c));
    c = MakeComplete().complete;
    --c.frameNumber;
    LUMAIDD_TEST_ASSERT(!ipc::Matches(held, c));
    c = MakeComplete().complete;
    ++c.slotIndex;
    LUMAIDD_TEST_ASSERT(!ipc::Matches(held, c));
    LUMAIDD_TEST_ASSERT(!ipc::Matches(protocol::FramePublication{}, protocol::FrameCompletion{}));
    return 0;
}

int TestVersionNegotiation()
{
    constexpr auto kMin = protocol::kProtocolVersionMin;
    constexpr auto kMax = protocol::kProtocolVersionMax;
    // The highest version in both ranges.
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(kMin, kMax) == kMax);
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(kMin, kMax + 5) == kMax);
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(kMax, kMax) == kMax);
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(kMin, kMin) == kMin);
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(1, 0xffff) == kMax);
    // No overlap.
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(kMax + 1, kMax + 5) == 0);
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(0xffff, 0xffff) == 0);
    if constexpr (kMin > 1) LUMAIDD_TEST_ASSERT(ipc::SelectVersion(1, kMin - 1) == 0);
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(0, 0) == 0);
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(0, kMax) == 0); // 0 is never a version.
    // Client minimum above its maximum.
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(kMax, kMin - 1) == 0);
    LUMAIDD_TEST_ASSERT(ipc::SelectVersion(kMax + 1, kMax) == 0);

    Packet packet;
    Message hello = MakeHello();
    hello.hello.minVersion = 3;
    hello.hello.maxVersion = 2;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(hello, packet));
    hello.hello.minVersion = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(hello, packet));
    // A client range above the driver's still encodes: Hello never depends on it.
    hello.hello = {static_cast<std::uint16_t>(kMax + 1), static_cast<std::uint16_t>(kMax + 9), 0};
    Message decoded;
    LUMAIDD_TEST_ASSERT(RoundTrip(hello, decoded) && decoded.hello.minVersion == kMax + 1);

    // Decode rejects min > max and min == 0 written on the wire.
    LUMAIDD_TEST_ASSERT(ipc::Encode(MakeHello(), packet));
    auto inverted = packet;
    inverted.bytes[ipc::kHeaderBytes + 1] = 9; // min 9 > max.
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(inverted), decoded));
    auto zeroMin = packet;
    zeroMin.bytes[ipc::kHeaderBytes + 1] = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(zeroMin), decoded));

    // Welcome: selected 0 (no common version) is a valid answer; a selection
    // outside the driver's own range or an inverted range is not.
    Message welcome = MakeWelcome();
    welcome.welcome.selectedVersion = 0;
    LUMAIDD_TEST_ASSERT(RoundTrip(welcome, decoded) && decoded.welcome.selectedVersion == 0);
    welcome = MakeWelcome();
    welcome.welcome.selectedVersion = static_cast<std::uint16_t>(kMax + 1);
    LUMAIDD_TEST_ASSERT(!ipc::Encode(welcome, packet));
    welcome = MakeWelcome();
    welcome.welcome.minVersion = static_cast<std::uint16_t>(kMax + 1);
    LUMAIDD_TEST_ASSERT(!ipc::Encode(welcome, packet));
    welcome = MakeWelcome();
    welcome.welcome.minVersion = 0;
    welcome.welcome.selectedVersion = 0;
    LUMAIDD_TEST_ASSERT(!ipc::Encode(welcome, packet));
    // A newer driver announcing a wider range is representable.
    welcome = MakeWelcome();
    welcome.welcome = {kMax, kMin, static_cast<std::uint16_t>(kMax + 3), 0};
    LUMAIDD_TEST_ASSERT(RoundTrip(welcome, decoded) && decoded.welcome.maxVersion == kMax + 3);
    return 0;
}

int TestHandshakeHeaderVersionIsFixed()
{
    static_assert(ipc::kHandshakeVersion == 1);
    Packet packet;
    for (const Message& base : {MakeHello(), MakeWelcome()}) {
        for (const std::uint16_t requested : {std::uint16_t{0}, std::uint16_t{1}, std::uint16_t{2}, std::uint16_t{0xffff}}) {
            Message m = base;
            m.version = requested; // Ignored for Hello and Welcome.
            LUMAIDD_TEST_ASSERT(ipc::Encode(m, packet));
            LUMAIDD_TEST_ASSERT(packet.bytes[4] == 0 && packet.bytes[5] == 1);
        }
        Message decoded;
        for (const std::uint16_t version : {std::uint16_t{0}, std::uint16_t{2}, std::uint16_t{0x0101}}) {
            auto bad = packet;
            bad.bytes[4] = static_cast<std::uint8_t>(version >> 8);
            bad.bytes[5] = static_cast<std::uint8_t>(version);
            LUMAIDD_TEST_ASSERT(!ipc::Decode(Bytes(bad), decoded));
        }
        LUMAIDD_TEST_ASSERT(ipc::Decode(Bytes(packet), decoded) && decoded.version == 1);
    }
    return 0;
}

int TestUnknownCapabilityBitsPassThrough()
{
    // Version 1 defines no capability bits; unknown bits must not make a
    // Hello or Welcome invalid (clients ignore what they do not know).
    static_assert(protocol::kDriverCapabilitiesV1 == 0);
    Message decoded;
    for (const std::uint32_t bits : {0x1u, 0x80000000u, 0xffffffffu}) {
        Message welcome = MakeWelcome();
        welcome.welcome.capabilities = bits;
        LUMAIDD_TEST_ASSERT(RoundTrip(welcome, decoded) && decoded.welcome.capabilities == bits);
        Message hello = MakeHello();
        hello.hello.capabilities = bits;
        LUMAIDD_TEST_ASSERT(RoundTrip(hello, decoded) && decoded.hello.capabilities == bits);
    }
    // Big-endian on the wire.
    Message welcome = MakeWelcome();
    welcome.welcome.capabilities = 0x01020304;
    Packet packet;
    LUMAIDD_TEST_ASSERT(ipc::Encode(welcome, packet));
    constexpr std::size_t at = ipc::kHeaderBytes + 6;
    LUMAIDD_TEST_ASSERT(packet.bytes[at] == 1 && packet.bytes[at + 1] == 2 && packet.bytes[at + 2] == 3 &&
                        packet.bytes[at + 3] == 4);
    return 0;
}

int TestPipeNameEncoding()
{
    ipc::InstanceId id;
    ipc::PipeName name;
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(LR"(SWD\LumaIddDriver\VirtualDisplay)", id));
    LUMAIDD_TEST_ASSERT(ipc::MakePipeName(id, name));
    LUMAIDD_TEST_ASSERT(std::wstring_view(name.data()) == LR"(\\.\pipe\LumaIddDriver.Frames.SWD!LUMAIDDDRIVER!VIRTUALDISPLAY)");

    ipc::InstanceId lower;
    ipc::PipeName lowerName;
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(LR"(swd\lumaidddriver\virtualdisplay)", lower));
    LUMAIDD_TEST_ASSERT(ipc::MakePipeName(lower, lowerName) && lowerName == name);

    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(LR"(SWD\Luma.Idd\Display.)", id));
    LUMAIDD_TEST_ASSERT(ipc::MakePipeName(id, name));
    LUMAIDD_TEST_ASSERT(std::wstring_view(name.data()) == LR"(\\.\pipe\LumaIddDriver.Frames.SWD!LUMA~IDD!DISPLAY~)");

    ipc::PipeName other;
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(LR"(SWD\LumaIddDriver\Other)", id));
    LUMAIDD_TEST_ASSERT(ipc::MakePipeName(id, other) && other != lowerName);

    // The longest identity fits, with a terminating NUL.
    std::wstring longest = LR"(SWD\LumaIddDriver\)";
    longest.resize(ipc::kMaxInstanceBytes, L'Z');
    LUMAIDD_TEST_ASSERT(ipc::SetInstanceId(longest, id) && ipc::MakePipeName(id, name));
    LUMAIDD_TEST_ASSERT(std::wstring_view(name.data()).size() == std::wstring_view(ipc::kPipePrefix).size() + 199);

    // An invalid identity produces no name.
    ipc::InstanceId forged{};
    forged.size = 3;
    forged.text[0] = 'A';
    forged.text[1] = 'B';
    forged.text[2] = 'C';
    name[0] = L'x';
    LUMAIDD_TEST_ASSERT(!ipc::MakePipeName(forged, name) && name == ipc::PipeName{});
    return 0;
}

} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(TestEveryMessageRoundTrips() == 0);
    LUMAIDD_TEST_ASSERT(TestPayloadSizesMatchDocumentation() == 0);
    LUMAIDD_TEST_ASSERT(TestHeaderCorruptionIsRejected() == 0);
    LUMAIDD_TEST_ASSERT(TestPayloadSizeMustMatchType() == 0);
    LUMAIDD_TEST_ASSERT(TestInstanceIdValidation() == 0);
    LUMAIDD_TEST_ASSERT(TestResourceNamesAreValidated() == 0);
    LUMAIDD_TEST_ASSERT(TestResourcesSizeGenerationAndFormat() == 0);
    LUMAIDD_TEST_ASSERT(TestFrameReadyCompleteValidation() == 0);
    LUMAIDD_TEST_ASSERT(TestVersionNegotiation() == 0);
    LUMAIDD_TEST_ASSERT(TestHandshakeHeaderVersionIsFixed() == 0);
    LUMAIDD_TEST_ASSERT(TestUnknownCapabilityBitsPassThrough() == 0);
    LUMAIDD_TEST_ASSERT(TestPipeNameEncoding() == 0);
    return 0;
}

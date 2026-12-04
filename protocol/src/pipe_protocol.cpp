// SPDX-License-Identifier: MS-PL
#include "lumaidd/protocol/pipe_protocol.h"

#include <bit>

namespace lumaidd::protocol::ipc {
namespace {
constexpr std::uint32_t kMagic = 0x4c494444; // 'LIDD'
constexpr char kHex[] = "0123456789abcdef";
constexpr std::size_t kNonceOffset = kNamePrefix.size() + 16 + 1;

bool ValidId(const InstanceId& id) noexcept
{
    if (!id.size || id.size > id.text.size()) return false;
    unsigned separators = 0;
    for (std::size_t i = 0; i < id.size; ++i) {
        const char c = id.text[i];
        if (c == '\\') {
            if (!i || i + 1 == id.size || id.text[i - 1] == '\\') return false;
            ++separators;
        } else if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') &&
                   c != '&' && c != '-' && c != '_' && c != '.' && c != '{' && c != '}') return false;
    }
    return separators == 2;
}

bool ValidNames(const Resources& r) noexcept
{
    // Decode the first nonce, then require the *entire* canonical name of each
    // indexed slot. Reject embedded NULs, path injection, mixed offers and aliases.
    GenerationRandom random{};
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' :
        c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i < random.size(); ++i) {
        const int hi = digit(r.names[0][kNonceOffset + 2*i]);
        const int lo = digit(r.names[0][kNonceOffset + 2*i + 1]);
        if (hi < 0 || lo < 0) return false;
        random[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    for (std::uint32_t i = 0; i < r.names.size(); ++i)
        if (r.names[i] != MakeResourceName(r.generation, random, i)) return false;
    return true;
}

constexpr bool IsHandshake(Type type) noexcept
{
    return type == Type::Hello || type == Type::Welcome;
}

constexpr bool IsSupported(std::uint16_t version) noexcept
{
    return version >= kProtocolVersionMin && version <= kProtocolVersionMax;
}

constexpr std::size_t PayloadSize(Type type, std::uint16_t idSize) noexcept
{
    switch (type) {
    case Type::Hello: return kHelloFixedBytes + idSize;
    case Type::Welcome: return kWelcomeFixedBytes + idSize;
    case Type::Resources: return kResourcesBytes;
    case Type::Ready: return 8;
    case Type::Frame: return 36;
    case Type::Complete: return 20;
    default: return kMaxBytes; // Not encodable.
    }
}

bool Valid(const Message& m) noexcept
{
    switch (m.type) {
    case Type::Hello:
        return m.hello.minVersion != 0 && m.hello.minVersion <= m.hello.maxVersion && ValidId(m.instance);
    case Type::Welcome: {
        const auto& w = m.welcome;
        if (w.minVersion == 0 || w.minVersion > w.maxVersion) return false;
        if (w.selectedVersion != 0 && (w.selectedVersion < w.minVersion || w.selectedVersion > w.maxVersion))
            return false;
        return ValidId(m.instance);
    }
    case Type::Ready: return m.readyGeneration != 0;
    case Type::Resources: {
        const auto& r = m.resources;
        if (!r.generation || !r.format || !IsValidModeSize(r.width, r.height)) return false;
        return ValidNames(r);
    }
    case Type::Frame:
        return m.frame.generation && m.frame.frameNumber && m.frame.slotIndex < kSharedTextureSlotCount &&
            m.frame.acquireKey && m.frame.releaseKey && m.frame.acquireKey != m.frame.releaseKey;
    case Type::Complete:
        return m.complete.generation && m.complete.frameNumber && m.complete.slotIndex < kSharedTextureSlotCount;
    default: return false;
    }
}

// Only called after checking the exact schema size. No native layout on wire.
struct Writer {
    std::uint8_t* p;
    template<class T> void Put(T v) noexcept {
        for (std::size_t i = sizeof(T); i != 0; --i) *p++ = static_cast<std::uint8_t>(v >> ((i - 1) * 8));
    }
};
struct Reader {
    const std::uint8_t* p;
    template<class T> T Get() noexcept {
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) v = (v << 8) | *p++;
        return static_cast<T>(v);
    }
};
} // namespace

std::uint16_t SelectVersion(std::uint16_t clientMin, std::uint16_t clientMax) noexcept
{
    const std::uint16_t high = clientMax < kProtocolVersionMax ? clientMax : kProtocolVersionMax;
    const std::uint16_t low = clientMin > kProtocolVersionMin ? clientMin : kProtocolVersionMin;
    return clientMin != 0 && low <= high ? high : 0;
}

bool SetInstanceId(std::wstring_view text, InstanceId& id) noexcept
{
    id = {};
    if (text.size() > id.text.size()) return false;
    InstanceId parsed{};
    parsed.size = static_cast<std::uint16_t>(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        auto c = text[i];
        if (c > 127) return false;
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
        parsed.text[i] = static_cast<char>(c);
    }
    if (!ValidId(parsed)) return false;
    id = parsed;
    return true;
}

bool MakePipeName(const InstanceId& id, PipeName& name) noexcept
{
    name = {};
    if (!ValidId(id)) return false;
    std::size_t n = 0;
    for (wchar_t c : std::wstring_view(kPipePrefix)) name[n++] = c;
    // Neither '!' nor '~' is accepted as input. Encode dots too, so a final
    // dot can never be trimmed by Win32 path normalization and alias a peer.
    for (std::size_t i = 0; i < id.size; ++i) {
        const char c = id.text[i];
        name[n++] = c == '\\' ? L'!' : c == '.' ? L'~' : static_cast<wchar_t>(c);
    }
    return true;
}

ResourceName MakeResourceName(std::uint64_t generation, const GenerationRandom& random, std::uint32_t slot) noexcept
{
    static_assert(kSharedTextureSlotCount <= 10);
    ResourceName name{};
    std::size_t n = 0;
    for (char c : kNamePrefix) name[n++] = c;
    for (unsigned i = 16; i != 0; --i) name[n++] = kHex[(generation >> ((i - 1) * 4)) & 15];
    name[n++] = '.';
    for (auto b : random) { name[n++] = kHex[b >> 4]; name[n++] = kHex[b & 15]; }
    name[n++] = '.';
    name[n] = static_cast<char>('0' + slot);
    return name;
}

std::array<wchar_t, kNameBytes + 1> WideResourceName(const ResourceName& name) noexcept
{
    std::array<wchar_t, kNameBytes + 1> wide{};
    for (std::size_t i = 0; i < name.size(); ++i) wide[i] = name[i];
    return wide;
}

bool Encode(const Message& m, Packet& packet) noexcept
{
    packet.size = 0;
    const auto n = PayloadSize(m.type, m.instance.size);
    const std::uint16_t version = IsHandshake(m.type) ? kHandshakeVersion : m.version;
    if (kHeaderBytes + n > kMaxBytes || !IsSupported(version) || !Valid(m)) return false;
    Writer w{packet.bytes.data()};
    w.Put(kMagic); w.Put(version); w.Put(static_cast<std::uint16_t>(m.type)); w.Put(static_cast<std::uint32_t>(n));
    switch (m.type) {
    case Type::Hello:
        w.Put(m.hello.minVersion); w.Put(m.hello.maxVersion); w.Put(m.hello.capabilities);
        break;
    case Type::Welcome:
        w.Put(m.welcome.selectedVersion); w.Put(m.welcome.minVersion); w.Put(m.welcome.maxVersion);
        w.Put(m.welcome.capabilities);
        break;
    case Type::Resources: {
        const auto& r = m.resources;
        w.Put(r.generation); w.Put(r.width); w.Put(r.height); w.Put(r.format);
        w.Put(r.adapter.lowPart); w.Put(std::bit_cast<std::uint32_t>(r.adapter.highPart));
        for (std::uint32_t i = 0; i < kSharedTextureSlotCount; ++i) {
            w.Put(i);
            for (char c : r.names[i]) w.Put(static_cast<std::uint8_t>(c));
        }
        break;
    }
    case Type::Ready: w.Put(m.readyGeneration); break;
    case Type::Frame:
        w.Put(m.frame.generation); w.Put(m.frame.frameNumber); w.Put(m.frame.slotIndex);
        w.Put(m.frame.acquireKey); w.Put(m.frame.releaseKey); break;
    case Type::Complete: w.Put(m.complete.generation); w.Put(m.complete.frameNumber); w.Put(m.complete.slotIndex); break;
    default: break;
    }
    if (IsHandshake(m.type)) {
        w.Put(m.instance.size);
        for (std::size_t i = 0; i < m.instance.size; ++i) w.Put(static_cast<std::uint8_t>(m.instance.text[i]));
    }
    packet.size = kHeaderBytes + n;
    return true;
}

bool Decode(std::span<const std::uint8_t> bytes, Message& message) noexcept
{
    if (bytes.size() < kHeaderBytes || bytes.size() > kMaxBytes) return false;
    Reader r{bytes.data()};
    if (r.Get<std::uint32_t>() != kMagic) return false;
    Message m{};
    m.version = r.Get<std::uint16_t>();
    m.type = static_cast<Type>(r.Get<std::uint16_t>());
    if (IsHandshake(m.type) ? m.version != kHandshakeVersion : !IsSupported(m.version)) return false;
    const auto n = r.Get<std::uint32_t>();
    if (n != bytes.size() - kHeaderBytes) return false;
    switch (m.type) {
    case Type::Hello:
        if (n < kHelloFixedBytes) return false;
        m.hello.minVersion = r.Get<std::uint16_t>(); m.hello.maxVersion = r.Get<std::uint16_t>();
        m.hello.capabilities = r.Get<std::uint32_t>();
        break;
    case Type::Welcome:
        if (n < kWelcomeFixedBytes) return false;
        m.welcome.selectedVersion = r.Get<std::uint16_t>(); m.welcome.minVersion = r.Get<std::uint16_t>();
        m.welcome.maxVersion = r.Get<std::uint16_t>(); m.welcome.capabilities = r.Get<std::uint32_t>();
        break;
    default: break;
    }
    if (IsHandshake(m.type)) {
        m.instance.size = r.Get<std::uint16_t>();
        if (m.instance.size > kMaxInstanceBytes) return false;
    }
    if (n != PayloadSize(m.type, m.instance.size)) return false;
    switch (m.type) {
    case Type::Hello: case Type::Welcome:
        for (std::size_t i = 0; i < m.instance.size; ++i) m.instance.text[i] = static_cast<char>(r.Get<std::uint8_t>());
        break;
    case Type::Resources: {
        auto& s = m.resources;
        s.generation = r.Get<std::uint64_t>(); s.width = r.Get<std::uint32_t>(); s.height = r.Get<std::uint32_t>();
        s.format = r.Get<std::uint32_t>(); s.adapter.lowPart = r.Get<std::uint32_t>();
        s.adapter.highPart = std::bit_cast<std::int32_t>(r.Get<std::uint32_t>());
        for (std::uint32_t i = 0; i < kSharedTextureSlotCount; ++i) {
            if (r.Get<std::uint32_t>() != i) return false;
            for (auto& c : s.names[i]) c = static_cast<char>(r.Get<std::uint8_t>());
        }
        break;
    }
    case Type::Ready: m.readyGeneration = r.Get<std::uint64_t>(); break;
    case Type::Frame:
        m.frame = {r.Get<std::uint64_t>(), r.Get<std::uint64_t>(), r.Get<std::uint32_t>(),
                   r.Get<std::uint64_t>(), r.Get<std::uint64_t>()}; break;
    case Type::Complete:
        m.complete = {r.Get<std::uint64_t>(), r.Get<std::uint64_t>(), r.Get<std::uint32_t>()}; break;
    default: break;
    }
    if (!Valid(m)) return false;
    message = m;
    return true;
}

bool Matches(const FramePublication& held, const FrameCompletion& c) noexcept
{
    return c.generation != 0 && c.frameNumber != 0 && c.slotIndex < kSharedTextureSlotCount &&
        c.generation == held.generation && c.frameNumber == held.frameNumber && c.slotIndex == held.slotIndex;
}
} // namespace lumaidd::protocol::ipc

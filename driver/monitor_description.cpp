// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
#include "monitor_description.h"

#include "lumaidd/protocol/device_contract.h"

namespace lumaidd::driver {
namespace {

constexpr std::uint32_t kRefresh = protocol::kRefreshHz;

// Reduced blanking used for every generated timing. The values only need to
// form a valid timing: the virtual monitor has no physical signal.
constexpr std::uint32_t kHFrontPorch = 8;
constexpr std::uint32_t kHSyncWidth = 32;
constexpr std::uint32_t kHBlank = 80;
constexpr std::uint32_t kVFrontPorch = 3;
constexpr std::uint32_t kVSyncWidth = 6;
constexpr std::uint32_t kVBlank = 20;

constexpr std::uint32_t kMaxEdidSide = 4095;
constexpr std::uint64_t kMaxEdidClock10kHz = 0xffff;

// Physical size of a 96 DPI panel.
constexpr std::uint32_t SizeMm(std::uint32_t pixels) noexcept
{
    return static_cast<std::uint32_t>((std::uint64_t{pixels} * 254 + 480) / 960);
}

constexpr std::uint64_t PixelClockHz(ModeSize mode, std::uint32_t refresh = kRefresh) noexcept
{
    return (std::uint64_t{mode.width} + kHBlank) * (std::uint64_t{mode.height} + kVBlank) * refresh;
}

// Timing of the EDID that follows the DisplayID section. Windows takes the
// panel's native resolution from this preferred timing, so it keeps the mode
// whenever possible and only lowers the refresh rate to fit the pixel clock.
// A side above 4095 pixels is scaled down, keeping the aspect ratio.
struct LegacyTiming {
    ModeSize mode;
    std::uint32_t refresh;
};

LegacyTiming MakeLegacyTiming(ModeSize mode) noexcept
{
    const std::uint32_t longest = mode.width > mode.height ? mode.width : mode.height;
    if (longest > kMaxEdidSide) {
        const auto scale = [longest](std::uint32_t side) {
            const auto scaled = static_cast<std::uint32_t>((std::uint64_t{side} * kMaxEdidSide + longest / 2) / longest);
            return scaled == 0 ? 1u : scaled;
        };
        mode = {scale(mode.width), scale(mode.height)};
    }
    const std::uint64_t perFrame = PixelClockHz(mode, 1);
    std::uint64_t refresh = kMaxEdidClock10kHz * 10000 / perFrame;
    if (refresh > kRefresh) refresh = kRefresh;
    if (refresh == 0) refresh = 1;
    return {mode, static_cast<std::uint32_t>(refresh)};
}

constexpr std::uint8_t Checksum(const std::uint8_t* begin, const std::uint8_t* end) noexcept
{
    unsigned sum = 0;
    for (auto p = begin; p != end; ++p) sum += *p;
    return static_cast<std::uint8_t>((256 - (sum & 0xff)) & 0xff);
}

constexpr bool ChecksumOk(std::span<const std::uint8_t> bytes) noexcept
{
    unsigned sum = 0;
    for (auto b : bytes) sum += b;
    return (sum & 0xff) == 0;
}

void PutLe16(std::uint8_t* p, std::uint32_t value) noexcept
{
    p[0] = static_cast<std::uint8_t>(value);
    p[1] = static_cast<std::uint8_t>(value >> 8);
}

void PutLe32(std::uint8_t* p, std::uint32_t value) noexcept
{
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

std::uint32_t GetLe16(const std::uint8_t* p) noexcept
{
    return p[0] | (std::uint32_t{p[1]} << 8);
}

// EDID 1.4 detailed timing descriptor (18 bytes).
void PutDetailedTiming(std::uint8_t* d, ModeSize mode, std::uint32_t refresh, PhysicalSize physical) noexcept
{
    auto clock = static_cast<std::uint32_t>((PixelClockHz(mode, refresh) + 9999) / 10000);
    if (clock > kMaxEdidClock10kHz) clock = kMaxEdidClock10kHz;
    const std::uint32_t hMm = physical.widthMm > 4095 ? 4095 : physical.widthMm;
    const std::uint32_t vMm = physical.heightMm > 4095 ? 4095 : physical.heightMm;
    PutLe16(d, clock);
    d[2] = static_cast<std::uint8_t>(mode.width);
    d[3] = static_cast<std::uint8_t>(kHBlank);
    d[4] = static_cast<std::uint8_t>(((mode.width >> 8) & 0xf) << 4 | ((kHBlank >> 8) & 0xf));
    d[5] = static_cast<std::uint8_t>(mode.height);
    d[6] = static_cast<std::uint8_t>(kVBlank);
    d[7] = static_cast<std::uint8_t>(((mode.height >> 8) & 0xf) << 4 | ((kVBlank >> 8) & 0xf));
    d[8] = static_cast<std::uint8_t>(kHFrontPorch);
    d[9] = static_cast<std::uint8_t>(kHSyncWidth);
    d[10] = static_cast<std::uint8_t>((kVFrontPorch & 0xf) << 4 | (kVSyncWidth & 0xf));
    d[11] = static_cast<std::uint8_t>(((kHFrontPorch >> 8) & 3) << 6 | ((kHSyncWidth >> 8) & 3) << 4 |
        ((kVFrontPorch >> 4) & 3) << 2 | ((kVSyncWidth >> 4) & 3));
    d[12] = static_cast<std::uint8_t>(hMm);
    d[13] = static_cast<std::uint8_t>(vMm);
    d[14] = static_cast<std::uint8_t>(((hMm >> 8) & 0xf) << 4 | ((vMm >> 8) & 0xf));
    d[15] = 0;
    d[16] = 0;
    d[17] = 0x1e; // Digital separate sync, positive vertical and horizontal sync.
}

// EDID 1.4 base block with one detailed timing (the preferred mode), the
// display product name and an unused descriptor.
void BuildEdid(std::uint8_t* e, ModeSize timing, std::uint32_t refresh, PhysicalSize physical,
               std::string_view name, std::uint32_t serial) noexcept
{
    for (std::size_t i = 0; i < kEdidBytes; ++i) e[i] = 0;
    constexpr std::uint8_t header[]{0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    for (std::size_t i = 0; i < sizeof(header); ++i) e[i] = header[i];
    const std::uint32_t vendor = (std::uint32_t(kManufacturerId[0] - '@') << 10) |
        (std::uint32_t(kManufacturerId[1] - '@') << 5) | std::uint32_t(kManufacturerId[2] - '@');
    e[8] = static_cast<std::uint8_t>(vendor >> 8); // Big-endian.
    e[9] = static_cast<std::uint8_t>(vendor);
    PutLe16(e + 10, kProductCode);
    PutLe32(e + 12, serial);
    e[16] = 0;               // Week not specified.
    e[17] = 2026 - 1990;     // Year of manufacture.
    e[18] = 1;               // EDID 1.4
    e[19] = 4;
    e[20] = 0xa0;            // Digital input, 8 bits per color, interface not defined.
    const std::uint32_t hCm = (physical.widthMm + 5) / 10;
    const std::uint32_t vCm = (physical.heightMm + 5) / 10;
    e[21] = static_cast<std::uint8_t>(hCm == 0 ? 1 : hCm > 255 ? 255 : hCm);
    e[22] = static_cast<std::uint8_t>(vCm == 0 ? 1 : vCm > 255 ? 255 : vCm);
    e[23] = 120;             // Gamma 2.2
    e[24] = 0x06;            // RGB 4:4:4, sRGB default color space, preferred timing is native.
    // sRGB chromaticity: R 0.640/0.330, G 0.300/0.600, B 0.150/0.060, W 0.3127/0.3290.
    constexpr std::uint8_t srgb[]{0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
    for (std::size_t i = 0; i < sizeof(srgb); ++i) e[25 + i] = srgb[i];
    // No established timings (35-37); standard timings unused (38-53).
    for (std::size_t i = 38; i < 54; ++i) e[i] = 0x01;
    PutDetailedTiming(e + 54, timing, refresh, physical);
    // Display product name descriptor.
    std::uint8_t* n = e + 72;
    n[3] = 0xfc;
    std::size_t i = 0;
    for (; i < name.size() && i < 13; ++i) n[5 + i] = static_cast<std::uint8_t>(name[i]);
    if (i < 13) n[5 + i++] = 0x0a;
    for (; i < 13; ++i) n[5 + i] = 0x20;
    // Two dummy descriptors.
    e[90 + 3] = 0x10;
    e[108 + 3] = 0x10;
    e[126] = 0; // No extension blocks.
    e[127] = Checksum(e, e + 127);
}

// 12-bit DisplayID chromaticity pair (CIE 1931 x and y in 1/4096 units).
std::uint8_t* PutChroma(std::uint8_t* p, std::uint32_t x, std::uint32_t y) noexcept
{
    p[0] = static_cast<std::uint8_t>(x);
    p[1] = static_cast<std::uint8_t>(((x >> 8) & 0xf) | ((y & 0xf) << 4));
    p[2] = static_cast<std::uint8_t>(y >> 4);
    return p + 3;
}

// DisplayID 2.0 base section: Product Identification (0x20), Display
// Parameters (0x21) with the physical size, and one Type VII detailed timing
// (0x22) marked preferred.
std::size_t BuildDisplayId(std::uint8_t* s, ModeSize mode, PhysicalSize physical, std::string_view name,
                           std::uint32_t serial) noexcept
{
    std::size_t n = 4;
    // Product Identification Data Block.
    s[n++] = 0x20;
    s[n++] = 0x00;
    const std::size_t productLength = 12 + name.size();
    s[n++] = static_cast<std::uint8_t>(productLength);
    s[n++] = 0; s[n++] = 0; s[n++] = 0;  // No IEEE OUI assigned.
    PutLe16(s + n, kProductCode); n += 2;
    PutLe32(s + n, serial); n += 4;
    s[n++] = 0;                          // Week not specified.
    s[n++] = 2026 - 2000;                // Year of manufacture.
    s[n++] = static_cast<std::uint8_t>(name.size());
    for (char c : name) s[n++] = static_cast<std::uint8_t>(c);
    // Display Parameters Data Block with the physical size.
    s[n++] = 0x21;
    s[n++] = 0x00;                       // Image size in 0.1 mm units.
    s[n++] = 29;
    PutLe16(s + n, physical.widthMm > 6553 ? 0xffff : physical.widthMm * 10); n += 2;
    PutLe16(s + n, physical.heightMm > 6553 ? 0xffff : physical.heightMm * 10); n += 2;
    PutLe16(s + n, mode.width); n += 2;  // Native pixel format.
    PutLe16(s + n, mode.height); n += 2;
    s[n++] = 0x00;                       // Scan left-right, top-bottom; CIE 1931 chromaticity.
    // sRGB primaries and D65 white point.
    std::uint8_t* chroma = s + n;
    chroma = PutChroma(chroma, 2621, 1352);
    chroma = PutChroma(chroma, 1229, 2458);
    chroma = PutChroma(chroma, 614, 246);
    chroma = PutChroma(chroma, 1281, 1348);
    n = static_cast<std::size_t>(chroma - s);
    for (int i = 0; i < 6; ++i) s[n++] = 0; // Luminance not specified.
    s[n++] = 0x02;                       // 8 bits per color, technology not specified.
    s[n++] = 120;                        // Gamma 2.2
    // Type VII Timing Data Block, one 20-byte descriptor.
    s[n++] = 0x22;
    s[n++] = 0x00;
    s[n++] = 20;
    const std::uint64_t clockKHz = (PixelClockHz(mode) + 999) / 1000;
    const auto clock = static_cast<std::uint32_t>(clockKHz - 1);
    s[n++] = static_cast<std::uint8_t>(clock);
    s[n++] = static_cast<std::uint8_t>(clock >> 8);
    s[n++] = static_cast<std::uint8_t>(clock >> 16);
    s[n++] = 0x88;                       // Preferred timing; aspect ratio from the active size.
    PutLe16(s + n, mode.width - 1); n += 2;
    PutLe16(s + n, kHBlank - 1); n += 2;
    PutLe16(s + n, (kHFrontPorch - 1) | 0x8000); n += 2; // Positive horizontal sync.
    PutLe16(s + n, kHSyncWidth - 1); n += 2;
    PutLe16(s + n, mode.height - 1); n += 2;
    PutLe16(s + n, kVBlank - 1); n += 2;
    PutLe16(s + n, (kVFrontPorch - 1) | 0x8000); n += 2; // Positive vertical sync.
    PutLe16(s + n, kVSyncWidth - 1); n += 2;
    // Section header and checksum.
    s[0] = 0x20;                                     // DisplayID 2.0
    s[1] = static_cast<std::uint8_t>(n - 4);         // Payload bytes.
    s[2] = 0x02;                                     // Primary use case: generic display.
    s[3] = 0x00;                                     // No extension sections.
    s[n] = Checksum(s, s + n);
    return n + 1;
}

ModeSize ParseEdid(std::span<const std::uint8_t> e) noexcept
{
    constexpr std::uint8_t header[]{0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    if (e.size() != kEdidBytes || !ChecksumOk(e)) return {};
    for (std::size_t i = 0; i < sizeof(header); ++i)
        if (e[i] != header[i]) return {};
    const std::uint8_t* d = e.data() + 54;
    if (GetLe16(d) == 0) return {};
    const std::uint32_t width = d[2] | (std::uint32_t(d[4] >> 4) << 8);
    const std::uint32_t height = d[5] | (std::uint32_t(d[7] >> 4) << 8);
    return IsSupportedModeSize(width, height) ? ModeSize{width, height} : ModeSize{};
}

ModeSize ParseDisplayId(std::span<const std::uint8_t> bytes, std::size_t& sectionSize) noexcept
{
    sectionSize = 0;
    if (bytes.size() < 5 || bytes[0] != 0x20) return {};
    const std::size_t payload = bytes[1];
    const std::size_t size = 4 + payload + 1;
    if (bytes.size() < size || !ChecksumOk(bytes.first(size))) return {};
    sectionSize = size;
    std::size_t n = 4;
    while (n + 3 <= 4 + payload) {
        const std::uint8_t tag = bytes[n];
        const std::size_t length = bytes[n + 2];
        if (n + 3 + length > 4 + payload) return {};
        if (tag == 0x22 && length >= 20) {
            const std::uint8_t* t = bytes.data() + n + 3;
            const std::uint32_t width = GetLe16(t + 4) + 1;
            const std::uint32_t height = GetLe16(t + 12) + 1;
            return IsSupportedModeSize(width, height) ? ModeSize{width, height} : ModeSize{};
        }
        n += 3 + length;
    }
    return {};
}

std::uint64_t Fnv1a64(std::wstring_view text, std::uint64_t basis) noexcept
{
    std::uint64_t hash = basis;
    for (wchar_t c : text) {
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
        hash ^= static_cast<std::uint16_t>(c) & 0xff;
        hash *= 0x100000001b3ull;
        hash ^= static_cast<std::uint16_t>(c) >> 8;
        hash *= 0x100000001b3ull;
    }
    return hash;
}

} // namespace

bool FitsEdidTiming(ModeSize mode) noexcept
{
    return mode.IsSet() && mode.width <= kMaxEdidSide && mode.height <= kMaxEdidSide &&
        (PixelClockHz(mode) + 9999) / 10000 <= kMaxEdidClock10kHz;
}

PhysicalSize DefaultPhysicalSize(ModeSize mode) noexcept
{
    // At least 1 mm, so even a 1-pixel side has a valid size.
    const auto side = [](std::uint32_t pixels) {
        const std::uint32_t mm = SizeMm(pixels);
        return mm == 0 ? 1u : mm;
    };
    return {side(mode.width), side(mode.height)};
}

bool BuildMonitorDescription(ModeSize mode, PhysicalSize physical, std::string_view name, std::uint32_t serial,
                             MonitorDescription& description) noexcept
{
    description = {};
    if (!IsSupportedModeSize(mode) || !protocol::IsValidMonitorName(name) || physical.widthMm == 0 ||
        physical.heightMm == 0) {
        return false;
    }
    if (FitsEdidTiming(mode)) {
        description.kind = DescriptionKind::Edid;
        BuildEdid(description.bytes.data(), mode, kRefresh, physical, name, serial);
        description.size = kEdidBytes;
        return true;
    }
    description.kind = DescriptionKind::DisplayIdAndEdid;
    const std::size_t displayId = BuildDisplayId(description.bytes.data(), mode, physical, name, serial);
    const LegacyTiming legacy = MakeLegacyTiming(mode);
    BuildEdid(description.bytes.data() + displayId, legacy.mode, legacy.refresh, physical, name, serial);
    description.size = displayId + kEdidBytes;
    return true;
}

bool BuildMonitorDescription(ModeSize mode, std::string_view name, std::uint32_t serial,
                             MonitorDescription& description) noexcept
{
    return BuildMonitorDescription(mode, DefaultPhysicalSize(mode), name, serial, description);
}

ModeSize ParseMonitorDescription(DescriptionKind kind, std::span<const std::uint8_t> bytes) noexcept
{
    if (kind == DescriptionKind::Edid) return ParseEdid(bytes);
    if (kind != DescriptionKind::DisplayIdAndEdid) return {};
    std::size_t sectionSize = 0;
    const ModeSize mode = ParseDisplayId(bytes, sectionSize);
    if (!mode.IsSet() || bytes.size() != sectionSize + kEdidBytes) return {};
    // The trailing EDID must be valid too; its timing is the legacy fallback.
    return ParseEdid(bytes.subspan(sectionSize)).IsSet() ? mode : ModeSize{};
}

std::uint32_t MonitorSerialNumber(std::wstring_view instanceId) noexcept
{
    const std::uint64_t hash = Fnv1a64(instanceId, 0xcbf29ce484222325ull);
    const auto serial = static_cast<std::uint32_t>(hash ^ (hash >> 32));
    return serial == 0 ? 1 : serial;
}

std::array<std::uint8_t, 16> MonitorContainerBytes(std::wstring_view instanceId) noexcept
{
    const std::uint64_t a = Fnv1a64(instanceId, 0x6c62272e07bb0142ull);
    const std::uint64_t b = Fnv1a64(instanceId, 0x9ae16a3b2f90404full);
    std::array<std::uint8_t, 16> bytes{};
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<std::uint8_t>(a >> (8 * i));
        bytes[8 + i] = static_cast<std::uint8_t>(b >> (8 * i));
    }
    bytes[7] = static_cast<std::uint8_t>((bytes[7] & 0x0f) | 0x50); // Name-based (version 5) layout.
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3f) | 0x80); // RFC 4122 variant.
    return bytes;
}

} // namespace lumaidd::driver

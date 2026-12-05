// SPDX-License-Identifier: MS-PL
// Generated EDID / DisplayID monitor descriptions (driver/monitor_description.cpp).

#include "monitor_description.h"

#include "lumaidd/protocol/device_contract.h"
#include "test_assert.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace {
namespace driver = lumaidd::driver;
namespace protocol = lumaidd::protocol;
using driver::DescriptionKind;
using driver::ModeSize;
using driver::MonitorDescription;

constexpr std::uint32_t kSerial = 0x12345678;
constexpr std::size_t kNameDescriptor = 72;

bool SumIsZero(std::span<const std::uint8_t> bytes)
{
    unsigned sum = 0;
    for (const auto b : bytes) sum += b;
    return (sum & 0xff) == 0;
}

std::span<const std::uint8_t> Bytes(const MonitorDescription& d)
{
    return {d.bytes.data(), d.size};
}

// The EDID block of a description: all of it, or the part after DisplayID.
std::span<const std::uint8_t> Edid(const MonitorDescription& d)
{
    return Bytes(d).last(driver::kEdidBytes);
}

bool Build(ModeSize mode, MonitorDescription& d, std::string_view name = protocol::kDefaultMonitorName,
           std::uint32_t serial = kSerial)
{
    return driver::BuildMonitorDescription(mode, name, serial, d);
}

ModeSize Parse(const MonitorDescription& d)
{
    return driver::ParseMonitorDescription(d.kind, Bytes(d));
}

// Header, checksum, no extension blocks, manufacturer and product, serial.
bool ValidEdidIdentity(std::span<const std::uint8_t> e, std::uint32_t serial)
{
    constexpr std::uint8_t header[]{0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    if (e.size() != driver::kEdidBytes || !SumIsZero(e)) return false;
    for (std::size_t i = 0; i < sizeof(header); ++i)
        if (e[i] != header[i]) return false;
    // "LID": three 5-bit letters ('A' = 1), big-endian.
    const unsigned vendor = (unsigned{e[8]} << 8) | e[9];
    const char letters[]{static_cast<char>('@' + ((vendor >> 10) & 31)), static_cast<char>('@' + ((vendor >> 5) & 31)),
                         static_cast<char>('@' + (vendor & 31))};
    if ((vendor & 0x8000) != 0 || std::string_view(letters, 3) != driver::kManufacturerId) return false;
    if (e[10] != 0x01 || e[11] != 0x00) return false; // Product code 1, little-endian.
    const std::uint32_t storedSerial = e[12] | (std::uint32_t{e[13]} << 8) | (std::uint32_t{e[14]} << 16) |
        (std::uint32_t{e[15]} << 24);
    return storedSerial == serial && e[18] == 1 && e[19] == 4 && e[126] == 0;
}

// The text of the display product name descriptor (tag 0xfc), up to the 0x0a
// terminator; padding after it must be spaces.
bool ProductName(std::span<const std::uint8_t> e, std::string_view& name)
{
    const std::uint8_t* n = e.data() + kNameDescriptor;
    if (n[0] != 0 || n[1] != 0 || n[2] != 0 || n[3] != 0xfc || n[4] != 0) return false;
    std::size_t length = 0;
    while (length < 13 && n[5 + length] != 0x0a) ++length;
    for (std::size_t i = length + 1; i < 13; ++i)
        if (n[5 + i] != 0x20) return false;
    name = std::string_view(reinterpret_cast<const char*>(n + 5), length);
    return true;
}

int TestEdidIdentityAndChecksum()
{
    static_assert(std::string_view(driver::kManufacturerId) == "LID" && driver::kProductCode == 1);
    MonitorDescription d;
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, d));
    LUMAIDD_TEST_ASSERT(d.kind == DescriptionKind::Edid && d.size == driver::kEdidBytes);
    LUMAIDD_TEST_ASSERT(ValidEdidIdentity(Edid(d), kSerial));
    // 'L' = 12, 'I' = 9, 'D' = 4: 0b0'01100'01001'00100.
    LUMAIDD_TEST_ASSERT(d.bytes[8] == 0x31 && d.bytes[9] == 0x24);

    // Every byte of the base block takes part in the checksum.
    for (const std::size_t i : {std::size_t{8}, std::size_t{54}, std::size_t{80}, std::size_t{127}}) {
        auto bad = d;
        ++bad.bytes[i];
        LUMAIDD_TEST_ASSERT(!SumIsZero(Edid(bad)));
        LUMAIDD_TEST_ASSERT(Parse(bad) == ModeSize{});
    }
    return 0;
}

int TestDisplayIdSectionChecksum()
{
    MonitorDescription d;
    LUMAIDD_TEST_ASSERT(Build({7680, 4320}, d));
    LUMAIDD_TEST_ASSERT(d.kind == DescriptionKind::DisplayIdAndEdid);
    // DisplayID 2.0 section: version 0x20, payload length, checksum over 5 + payload bytes.
    const std::size_t section = 4 + std::size_t{d.bytes[1]} + 1;
    LUMAIDD_TEST_ASSERT(d.bytes[0] == 0x20 && d.bytes[3] == 0); // No extension sections.
    LUMAIDD_TEST_ASSERT(section <= driver::kMaxDisplayIdBytes && d.size == section + driver::kEdidBytes);
    LUMAIDD_TEST_ASSERT(SumIsZero(Bytes(d).first(section)));
    // The trailing EDID is a complete block with its own checksum.
    LUMAIDD_TEST_ASSERT(ValidEdidIdentity(Edid(d), kSerial));

    for (const std::size_t i : {std::size_t{1}, std::size_t{4}, section - 1, section, d.size - 1}) {
        auto bad = d;
        ++bad.bytes[i];
        LUMAIDD_TEST_ASSERT(Parse(bad) == ModeSize{});
    }
    return 0;
}

int TestMonitorName()
{
    static_assert(std::string_view(protocol::kDefaultMonitorName) == "LumaIdd");
    MonitorDescription d;
    std::string_view name;
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, d));
    LUMAIDD_TEST_ASSERT(ProductName(Edid(d), name) && name == "LumaIdd");

    // 13 characters fill the descriptor exactly, without a terminator.
    constexpr std::string_view full = "ABCDEFGHIJKLM";
    static_assert(full.size() == protocol::kMaxMonitorNameChars);
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, d, full));
    LUMAIDD_TEST_ASSERT(ProductName(Edid(d), name) && name == full);
    LUMAIDD_TEST_ASSERT(d.bytes[kNameDescriptor + 5 + 12] == 'M');

    // 12 characters: terminator, no padding.
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, d, full.substr(0, 12)));
    LUMAIDD_TEST_ASSERT(ProductName(Edid(d), name) && name == full.substr(0, 12));
    LUMAIDD_TEST_ASSERT(d.bytes[kNameDescriptor + 5 + 12] == 0x0a);

    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, d, "A"));
    LUMAIDD_TEST_ASSERT(ProductName(Edid(d), name) && name == "A");
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, d, " ~!"));
    LUMAIDD_TEST_ASSERT(ProductName(Edid(d), name) && name == " ~!");

    // The DisplayID product block carries the name too, and the EDID after it.
    LUMAIDD_TEST_ASSERT(Build({8192, 4320}, d, full));
    LUMAIDD_TEST_ASSERT(d.bytes[4] == 0x20 && d.bytes[6] == 12 + full.size() && d.bytes[4 + 3 + 11] == full.size());
    LUMAIDD_TEST_ASSERT(std::string_view(reinterpret_cast<const char*>(d.bytes.data() + 4 + 3 + 12), full.size()) == full);
    LUMAIDD_TEST_ASSERT(ProductName(Edid(d), name) && name == full);

    // Invalid names are rejected and leave an empty description.
    constexpr std::string_view invalid[]{"", "ABCDEFGHIJKLMN", std::string_view("A\0B", 3), "Tab\there", "\x7f",
                                         "Caf\xc3\xa9"};
    for (const auto bad : invalid) {
        d.size = 5;
        LUMAIDD_TEST_ASSERT(!Build({1920, 1080}, d, bad));
        LUMAIDD_TEST_ASSERT(d.size == 0);
    }
    return 0;
}

int TestSerialNumber()
{
    constexpr std::wstring_view id = LR"(SWD\LumaIddDriver\VirtualDisplay)";
    const std::uint32_t serial = driver::MonitorSerialNumber(id);
    LUMAIDD_TEST_ASSERT(serial != 0);
    LUMAIDD_TEST_ASSERT(driver::MonitorSerialNumber(id) == serial);
    LUMAIDD_TEST_ASSERT(driver::MonitorSerialNumber(LR"(swd\lumaidddriver\virtualdisplay)") == serial);
    LUMAIDD_TEST_ASSERT(driver::MonitorSerialNumber(LR"(SWD\LumaIddDriver\VirtualDisplay2)") != serial);
    LUMAIDD_TEST_ASSERT(driver::MonitorSerialNumber(LR"(SWD\LumaIddDriver\Studio)") != serial);
    LUMAIDD_TEST_ASSERT(driver::MonitorSerialNumber(LR"(SWD\LumaIddDriver\Studio)") !=
                        driver::MonitorSerialNumber(LR"(SWD\LumaIddDriver\Studi0)"));

    const auto container = driver::MonitorContainerBytes(id);
    LUMAIDD_TEST_ASSERT(driver::MonitorContainerBytes(id) == container);
    LUMAIDD_TEST_ASSERT(driver::MonitorContainerBytes(LR"(swd\lumaidddriver\virtualdisplay)") == container);
    LUMAIDD_TEST_ASSERT(driver::MonitorContainerBytes(LR"(SWD\LumaIddDriver\Studio)") != container);
    LUMAIDD_TEST_ASSERT((container[7] & 0xf0) == 0x50 && (container[8] & 0xc0) == 0x80);

    // The same instance builds the same description; another instance differs only in the serial.
    MonitorDescription a, b, c;
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, a, "LumaIdd", serial) && Build({1920, 1080}, b, "LumaIdd", serial));
    LUMAIDD_TEST_ASSERT(a.size == b.size && a.bytes == b.bytes && ValidEdidIdentity(Edid(a), serial));
    const std::uint32_t other = driver::MonitorSerialNumber(LR"(SWD\LumaIddDriver\Studio)");
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, c, "LumaIdd", other) && ValidEdidIdentity(Edid(c), other));
    LUMAIDD_TEST_ASSERT(c.bytes != a.bytes);
    return 0;
}

int TestCommonSizesUseEdidOnly()
{
    constexpr ModeSize sizes[]{{1920, 1080}, {2420, 1668}, {1668, 2420}, {2560, 1440}, {3840, 2160}, {1024, 768}};
    for (const auto mode : sizes) {
        MonitorDescription d;
        LUMAIDD_TEST_ASSERT(driver::FitsEdidTiming(mode));
        LUMAIDD_TEST_ASSERT(Build(mode, d));
        LUMAIDD_TEST_ASSERT(d.kind == DescriptionKind::Edid && d.size == driver::kEdidBytes);
        LUMAIDD_TEST_ASSERT(ValidEdidIdentity(Edid(d), kSerial));
        LUMAIDD_TEST_ASSERT(Parse(d) == mode);
        // The preferred timing is the first detailed descriptor, at 60 Hz.
        const std::uint8_t* t = d.bytes.data() + 54;
        const std::uint32_t clock10kHz = t[0] | (std::uint32_t{t[1]} << 8);
        const std::uint32_t hTotal = mode.width + (t[3] | (std::uint32_t(t[4] & 0xf) << 8));
        const std::uint32_t vTotal = mode.height + (t[6] | (std::uint32_t(t[7] & 0xf) << 8));
        const std::uint64_t exact = std::uint64_t{hTotal} * vTotal * protocol::kRefreshHz;
        LUMAIDD_TEST_ASSERT(std::uint64_t{clock10kHz} * 10000 >= exact && std::uint64_t{clock10kHz} * 10000 < exact + 10000);
    }
    return 0;
}

int TestLargeModesUseDisplayId()
{
    struct Case {
        ModeSize mode;
        bool edidOnly;
    };
    // Side limit 4095; pixel clock limit 655.35 MHz with the generated blanking
    // (width + 80) x (height + 20) x 60 Hz.
    constexpr Case cases[]{
        {{4095, 2160}, true},  {{4096, 2160}, false}, {{2160, 4095}, true}, {{2160, 4096}, false},
        {{3200, 3200}, true},  {{3300, 3300}, false}, {{4095, 4095}, false}, {{7680, 4320}, false},
        {{16384, 16384}, false}, {{16384, 1}, false}, {{1, 16384}, false}, {{1, 1}, true},
    };
    for (const auto& c : cases) {
        LUMAIDD_TEST_ASSERT(driver::FitsEdidTiming(c.mode) == c.edidOnly);
        MonitorDescription d;
        LUMAIDD_TEST_ASSERT(Build(c.mode, d));
        LUMAIDD_TEST_ASSERT(Parse(d) == c.mode);
        LUMAIDD_TEST_ASSERT(ValidEdidIdentity(Edid(d), kSerial));
        if (c.edidOnly) {
            LUMAIDD_TEST_ASSERT(d.kind == DescriptionKind::Edid && d.size == driver::kEdidBytes);
            continue;
        }
        // DisplayID first, then the EDID. Its legacy timing is the mode at a
        // lower refresh rate, scaled down (keeping the aspect ratio) if a side
        // exceeds 4095 pixels.
        LUMAIDD_TEST_ASSERT(d.kind == DescriptionKind::DisplayIdAndEdid && d.size > driver::kEdidBytes);
        LUMAIDD_TEST_ASSERT(d.size <= driver::kMaxDescriptionBytes && d.bytes[0] == 0x20);
        const ModeSize legacy = driver::ParseMonitorDescription(DescriptionKind::Edid, Edid(d));
        LUMAIDD_TEST_ASSERT(legacy.IsSet() && legacy.width <= 4095 && legacy.height <= 4095);
        const std::uint32_t longest = c.mode.width > c.mode.height ? c.mode.width : c.mode.height;
        if (longest <= 4095) {
            LUMAIDD_TEST_ASSERT(legacy == c.mode);
        } else {
            LUMAIDD_TEST_ASSERT((legacy.width == 4095) == (c.mode.width == longest));
            LUMAIDD_TEST_ASSERT((legacy.height == 4095) == (c.mode.height == longest));
            // Each scaled side is rounded, or 1 if it would round to 0.
            const std::int64_t cross = std::int64_t{legacy.width} * c.mode.height -
                std::int64_t{legacy.height} * c.mode.width;
            LUMAIDD_TEST_ASSERT((cross < 0 ? -cross : cross) <= std::int64_t{longest});
        }
        // Pixel clock within the EDID limit, refresh rate between 1 and 60 Hz.
        const std::uint8_t* t = Edid(d).data() + 54;
        const std::uint64_t clockHz = (t[0] | (std::uint64_t{t[1]} << 8)) * 10000;
        const std::uint64_t hTotal = legacy.width + (t[3] | (std::uint32_t(t[4] & 0xf) << 8));
        const std::uint64_t vTotal = legacy.height + (t[6] | (std::uint32_t(t[7] & 0xf) << 8));
        LUMAIDD_TEST_ASSERT(clockHz <= 655350000 && clockHz >= hTotal * vTotal);
        LUMAIDD_TEST_ASSERT(clockHz < hTotal * vTotal * protocol::kRefreshHz + 10000);
        // The DisplayID alone is not an EDID description.
        LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(DescriptionKind::Edid, Bytes(d)) == ModeSize{});
    }
    return 0;
}

// Image size of the EDID base block (cm) and of its preferred timing (mm).
struct EdidSize {
    unsigned widthCm, heightCm, widthMm, heightMm;
};

EdidSize EdidImageSize(std::span<const std::uint8_t> e)
{
    const std::uint8_t* t = e.data() + 54;
    return {e[21], e[22], t[12] | (unsigned(t[14] >> 4) << 8), t[13] | (unsigned(t[14] & 0xf) << 8)};
}

// Payload of the first DisplayID data block with the tag, or empty.
std::span<const std::uint8_t> DisplayIdBlock(const MonitorDescription& d, std::uint8_t tag)
{
    const std::size_t end = 4 + std::size_t{d.bytes[1]};
    for (std::size_t n = 4; n + 3 <= end;) {
        const std::size_t length = d.bytes[n + 2];
        if (d.bytes[n] == tag) return {d.bytes.data() + n + 3, length};
        n += 3 + length;
    }
    return {};
}

unsigned Le16(const std::uint8_t* p)
{
    return p[0] | (unsigned{p[1]} << 8);
}

int TestPhysicalSize()
{
    using driver::PhysicalSize;
    // Default: a 96 DPI panel, in whole millimeters.
    const PhysicalSize hd = driver::DefaultPhysicalSize({1920, 1080});
    LUMAIDD_TEST_ASSERT(hd.widthMm == 508 && hd.heightMm == 286);
    MonitorDescription d;
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, d));
    EdidSize size = EdidImageSize(Edid(d));
    LUMAIDD_TEST_ASSERT(size.widthCm == 51 && size.heightCm == 29 && size.widthMm == 508 && size.heightMm == 286);

    // A given size is written as is (cm rounded) and does not change the mode.
    LUMAIDD_TEST_ASSERT(driver::BuildMonitorDescription({3840, 2160}, {597, 336}, "LumaIdd", kSerial, d));
    LUMAIDD_TEST_ASSERT(d.kind == DescriptionKind::Edid && Parse(d) == (ModeSize{3840, 2160}));
    size = EdidImageSize(Edid(d));
    LUMAIDD_TEST_ASSERT(size.widthCm == 60 && size.heightCm == 34 && size.widthMm == 597 && size.heightMm == 336);

    // DisplayID path: the Display Parameters block (0x21) carries the size in
    // 0.1 mm and the native pixel format; the trailing EDID the same size.
    LUMAIDD_TEST_ASSERT(driver::BuildMonitorDescription({7680, 4320}, {1000, 563}, "LumaIdd", kSerial, d));
    LUMAIDD_TEST_ASSERT(d.kind == DescriptionKind::DisplayIdAndEdid && Parse(d) == (ModeSize{7680, 4320}));
    auto parameters = DisplayIdBlock(d, 0x21);
    LUMAIDD_TEST_ASSERT(parameters.size() == 29);
    LUMAIDD_TEST_ASSERT(Le16(&parameters[0]) == 10000 && Le16(&parameters[2]) == 5630);
    LUMAIDD_TEST_ASSERT(Le16(&parameters[4]) == 7680 && Le16(&parameters[6]) == 4320);
    size = EdidImageSize(Edid(d));
    LUMAIDD_TEST_ASSERT(size.widthCm == 100 && size.heightCm == 56 && size.widthMm == 1000 && size.heightMm == 563);

    // Defaults beyond the EDID fields: the EDID clamps (255 cm, 4095 mm), the
    // DisplayID block keeps the full size.
    const PhysicalSize huge = driver::DefaultPhysicalSize({16384, 16384});
    LUMAIDD_TEST_ASSERT(huge.widthMm == 4335 && huge.heightMm == 4335);
    // A 1-pixel side still gets a valid (non-zero) size.
    const PhysicalSize thin = driver::DefaultPhysicalSize({16384, 1});
    LUMAIDD_TEST_ASSERT(thin.widthMm == 4335 && thin.heightMm == 1);
    LUMAIDD_TEST_ASSERT(Build({16384, 16384}, d));
    parameters = DisplayIdBlock(d, 0x21);
    LUMAIDD_TEST_ASSERT(parameters.size() == 29 && Le16(&parameters[0]) == 43350 && Le16(&parameters[2]) == 43350);
    size = EdidImageSize(Edid(d));
    LUMAIDD_TEST_ASSERT(size.widthCm == 255 && size.heightCm == 255 && size.widthMm == 4095 && size.heightMm == 4095);

    // A zero side is rejected and leaves an empty description.
    for (const PhysicalSize bad : {PhysicalSize{0, 336}, PhysicalSize{597, 0}, PhysicalSize{}}) {
        d.size = 9;
        LUMAIDD_TEST_ASSERT(!driver::BuildMonitorDescription({1920, 1080}, bad, "LumaIdd", kSerial, d));
        LUMAIDD_TEST_ASSERT(d.size == 0);
    }

    // The creation-property range: both sides 1..4095 mm.
    static_assert(protocol::kMaxPhysicalSideMm == 4095);
    static_assert(protocol::IsValidPhysicalSize(1, 1) && protocol::IsValidPhysicalSize(4095, 4095));
    static_assert(!protocol::IsValidPhysicalSize(0, 336) && !protocol::IsValidPhysicalSize(597, 0));
    static_assert(!protocol::IsValidPhysicalSize(4096, 336) && !protocol::IsValidPhysicalSize(597, 4096));
    return 0;
}

int TestBoundarySizes()
{
    constexpr ModeSize valid[]{{1, 1}, {4095, 4095}, {4096, 2160}, {16384, 16384}};
    for (const auto mode : valid) {
        MonitorDescription d;
        LUMAIDD_TEST_ASSERT(Build(mode, d) && Parse(d) == mode);
    }
    constexpr ModeSize invalid[]{{0, 0}, {0, 1080}, {1920, 0}, {16385, 1080}, {1920, 16385}, {16385, 16385}};
    for (const auto mode : invalid) {
        MonitorDescription d;
        d.size = 7;
        LUMAIDD_TEST_ASSERT(!Build(mode, d) && d.size == 0);
    }
    LUMAIDD_TEST_ASSERT(!driver::FitsEdidTiming({}));
    return 0;
}

int TestParserRejectsMalformedInput()
{
    MonitorDescription edid, displayId;
    LUMAIDD_TEST_ASSERT(Build({1920, 1080}, edid) && Build({7680, 4320}, displayId));
    // Wrong kind for the bytes.
    LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(DescriptionKind::DisplayIdAndEdid, Bytes(edid)) == ModeSize{});
    LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(static_cast<DescriptionKind>(0), Bytes(edid)) == ModeSize{});
    LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(static_cast<DescriptionKind>(3), Bytes(displayId)) == ModeSize{});
    // Truncated or padded.
    LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(DescriptionKind::Edid, {}) == ModeSize{});
    LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(DescriptionKind::Edid, Bytes(edid).first(127)) == ModeSize{});
    LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(DescriptionKind::DisplayIdAndEdid, {}) == ModeSize{});
    LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(DescriptionKind::DisplayIdAndEdid,
                                                        Bytes(displayId).first(displayId.size - 1)) == ModeSize{});
    std::array<std::uint8_t, driver::kMaxDescriptionBytes + 1> padded{};
    for (std::size_t i = 0; i < displayId.size; ++i) padded[i] = displayId.bytes[i];
    LUMAIDD_TEST_ASSERT(driver::ParseMonitorDescription(DescriptionKind::DisplayIdAndEdid,
                                                        std::span(padded).first(displayId.size + 1)) == ModeSize{});
    // Broken EDID header with a recomputed checksum.
    auto header = edid;
    header.bytes[1] = 0xfe;
    header.bytes[127] = static_cast<std::uint8_t>(header.bytes[127] + 1);
    LUMAIDD_TEST_ASSERT(SumIsZero(Edid(header)) && Parse(header) == ModeSize{});
    // Zero pixel clock (not a detailed timing) with a recomputed checksum.
    auto noClock = edid;
    const unsigned clockSum = unsigned{noClock.bytes[54]} + noClock.bytes[55];
    noClock.bytes[54] = noClock.bytes[55] = 0;
    noClock.bytes[127] = static_cast<std::uint8_t>(noClock.bytes[127] + clockSum);
    LUMAIDD_TEST_ASSERT(SumIsZero(Edid(noClock)) && Parse(noClock) == ModeSize{});
    // Not DisplayID 2.0.
    auto version = displayId;
    version.bytes[0] = 0x12;
    LUMAIDD_TEST_ASSERT(Parse(version) == ModeSize{});
    return 0;
}

} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(TestEdidIdentityAndChecksum() == 0);
    LUMAIDD_TEST_ASSERT(TestDisplayIdSectionChecksum() == 0);
    LUMAIDD_TEST_ASSERT(TestMonitorName() == 0);
    LUMAIDD_TEST_ASSERT(TestSerialNumber() == 0);
    LUMAIDD_TEST_ASSERT(TestCommonSizesUseEdidOnly() == 0);
    LUMAIDD_TEST_ASSERT(TestLargeModesUseDisplayId() == 0);
    LUMAIDD_TEST_ASSERT(TestPhysicalSize() == 0);
    LUMAIDD_TEST_ASSERT(TestBoundarySizes() == 0);
    LUMAIDD_TEST_ASSERT(TestParserRejectsMalformedInput() == 0);
    return 0;
}

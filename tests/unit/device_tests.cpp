// SPDX-License-Identifier: MS-PL
// Argument validation of VirtualDisplay::Create and RemoveVirtualDisplay
// (sdk/src/device.cpp). Every call here has at least one invalid argument, so
// it is rejected before any system call: no device is ever created and no
// elevation is needed. See docs/device-creation.md.

#include "lumaidd/client/device.hpp"
#include "lumaidd/protocol/device_contract.h"
#include "test_assert.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace {
namespace protocol = lumaidd::protocol;
using lumaidd::client::DeviceResult;
using lumaidd::client::DeviceStatus;
using lumaidd::client::VirtualDisplay;
using lumaidd::client::VirtualDisplayConfig;

// The documented rules, written independently of the product predicates: a
// configuration passing this would create a real device and must never be used.
bool DocumentedInstanceName(std::wstring_view name)
{
    if (name.empty()) return true; // Default name.
    if (name.size() > 32) return false;
    for (const wchar_t c : name) {
        if (!((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-' ||
              c == L'_'))
            return false;
    }
    return true;
}

bool DocumentedMonitorName(std::string_view name)
{
    if (name.size() > 13) return false;
    for (const char c : name) {
        if (c < 0x20 || c > 0x7e) return false;
    }
    return true;
}

bool DocumentedValid(const VirtualDisplayConfig& config)
{
    // Physical size: both 0 (default) or both 1..4095 mm.
    const bool physical = (config.physicalWidthMm == 0 && config.physicalHeightMm == 0) ||
        (config.physicalWidthMm >= 1 && config.physicalWidthMm <= 4095 && config.physicalHeightMm >= 1 &&
         config.physicalHeightMm <= 4095);
    return DocumentedInstanceName(config.instanceName) && DocumentedMonitorName(config.monitorName) &&
        config.width >= 1 && config.width <= 16384 && config.height >= 1 && config.height <= 16384 && physical;
}

VirtualDisplayConfig Valid()
{
    VirtualDisplayConfig config;
    config.instanceName = L"LumaIddUnitTest";
    config.width = 1920;
    config.height = 1080;
    config.monitorName = "UnitTest";
    config.timeout = std::chrono::milliseconds{1};
    return config;
}

// Calls Create only for a configuration the documentation calls invalid.
int ExpectRejected(const VirtualDisplayConfig& config)
{
    LUMAIDD_TEST_ASSERT(!DocumentedValid(config));
    std::unique_ptr<VirtualDisplay> display;
    const DeviceResult result = VirtualDisplay::Create(config, display);
    LUMAIDD_TEST_ASSERT(result.status == DeviceStatus::InvalidArgument);
    LUMAIDD_TEST_ASSERT(result.hr == E_INVALIDARG);
    LUMAIDD_TEST_ASSERT(!display);
    return 0;
}

int TestInvalidInstanceNames()
{
    const std::wstring tooLong(33, L'A');
    const std::wstring withNul(L"Virtual\0Display", 15);
    const std::wstring_view names[]{
        tooLong, withNul, L"Virtual Display", L"Virtual.Display", LR"(Virtual\Display)", L"Virtual/Display",
        L"Display!", L"Display~", L"{Display}", L"Café", L"Ä"};
    for (const auto name : names) {
        auto config = Valid();
        config.instanceName = name;
        LUMAIDD_TEST_ASSERT(ExpectRejected(config) == 0);
    }
    return 0;
}

int TestInvalidMonitorNames()
{
    const std::string withNul("Luma\0Idd", 8);
    const std::string_view names[]{"ABCDEFGHIJKLMN", "LumaIdd Display", withNul, "Tab\there", "Line\n",
                                   "\x1f", "\x7f", "Caf\xc3\xa9"};
    for (const auto name : names) {
        auto config = Valid();
        config.monitorName = name;
        LUMAIDD_TEST_ASSERT(ExpectRejected(config) == 0);
    }
    return 0;
}

int TestInvalidSizes()
{
    struct Size {
        std::uint32_t width, height;
    };
    constexpr Size sizes[]{{0, 1080}, {1920, 0}, {0, 0}, {16385, 1080}, {1920, 16385}, {16385, 16385},
                           {0xffffffffu, 1080}};
    for (const auto& s : sizes) {
        auto config = Valid();
        config.width = s.width;
        config.height = s.height;
        LUMAIDD_TEST_ASSERT(ExpectRejected(config) == 0);
    }
    // An empty instance name and monitor name select the defaults, which are
    // valid, so the invalid size alone is what is reported.
    auto defaults = Valid();
    defaults.instanceName = {};
    defaults.monitorName = {};
    defaults.width = 0;
    LUMAIDD_TEST_ASSERT(ExpectRejected(defaults) == 0);
    return 0;
}

int TestInvalidPhysicalSizes()
{
    struct Size {
        std::uint32_t width, height;
    };
    // One side only, a side above 4095 mm, or an overflowing value.
    constexpr Size sizes[]{{597, 0}, {0, 336}, {4096, 336}, {597, 4096}, {4096, 4096}, {0xffffffffu, 336}};
    for (const auto& s : sizes) {
        auto config = Valid();
        config.physicalWidthMm = s.width;
        config.physicalHeightMm = s.height;
        LUMAIDD_TEST_ASSERT(ExpectRejected(config) == 0);
    }
    return 0;
}

int TestRemoveRejectsInvalidNames()
{
    const std::wstring tooLong(33, L'z');
    const std::wstring_view names[]{tooLong, L"Virtual Display", LR"(SWD\LumaIddDriver\VirtualDisplay)", L"a.b",
                                    L"Café"};
    for (const auto name : names) {
        LUMAIDD_TEST_ASSERT(!DocumentedInstanceName(name));
        const DeviceResult result = lumaidd::client::RemoveVirtualDisplay(name, std::chrono::milliseconds{1});
        LUMAIDD_TEST_ASSERT(result.status == DeviceStatus::InvalidArgument && result.hr == E_INVALIDARG);
    }
    return 0;
}

int TestContractLimits()
{
    // The product predicates agree with the documented boundaries.
    static_assert(protocol::kMaxInstanceNameChars == 32 && protocol::kMaxMonitorNameChars == 13);
    static_assert(protocol::IsValidInstanceName(L"abcdefghijklmnopqrstuvwxyzABCDEF"));
    static_assert(!protocol::IsValidInstanceName(L"abcdefghijklmnopqrstuvwxyzABCDEFG"));
    static_assert(protocol::IsValidInstanceName(L"A-z_09"));
    static_assert(!protocol::IsValidInstanceName(L""));
    static_assert(protocol::IsValidMonitorName(std::string_view{"ABCDEFGHIJKLM"}));
    static_assert(!protocol::IsValidMonitorName(std::string_view{"ABCDEFGHIJKLMN"}));
    static_assert(protocol::IsValidMonitorName(std::string_view{" ~"}));
    static_assert(!protocol::IsValidMonitorName(std::string_view{"\x7f"}));
    static_assert(!protocol::IsValidMonitorName(std::wstring_view{L"é"}));
    static_assert(protocol::IsValidMonitorName(std::string_view{protocol::kDefaultMonitorName}));
    static_assert(protocol::IsValidInstanceName(protocol::kDefaultInstanceName));
    return 0;
}

int TestInstanceId()
{
    using lumaidd::client::VirtualDisplayInstanceId;
    LUMAIDD_TEST_ASSERT(VirtualDisplayInstanceId(L"") == LR"(SWD\LumaIddDriver\VirtualDisplay)");
    LUMAIDD_TEST_ASSERT(VirtualDisplayInstanceId({}) == LR"(SWD\LumaIddDriver\VirtualDisplay)");
    LUMAIDD_TEST_ASSERT(VirtualDisplayInstanceId(protocol::kDefaultInstanceName) ==
                        VirtualDisplayInstanceId(L""));
    LUMAIDD_TEST_ASSERT(VirtualDisplayInstanceId(L"Studio") == LR"(SWD\LumaIddDriver\Studio)");
    LUMAIDD_TEST_ASSERT(VirtualDisplayInstanceId(L"a-B_9") == LR"(SWD\LumaIddDriver\a-B_9)");
    const std::wstring longest(32, L'x');
    LUMAIDD_TEST_ASSERT(VirtualDisplayInstanceId(longest) == LR"(SWD\LumaIddDriver\)" + longest);
    return 0;
}

} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(TestContractLimits() == 0);
    LUMAIDD_TEST_ASSERT(TestInvalidInstanceNames() == 0);
    LUMAIDD_TEST_ASSERT(TestInvalidMonitorNames() == 0);
    LUMAIDD_TEST_ASSERT(TestInvalidSizes() == 0);
    LUMAIDD_TEST_ASSERT(TestInvalidPhysicalSizes() == 0);
    LUMAIDD_TEST_ASSERT(TestRemoveRejectsInvalidNames() == 0);
    LUMAIDD_TEST_ASSERT(TestInstanceId() == 0);
    return 0;
}

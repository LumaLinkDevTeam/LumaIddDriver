// SPDX-License-Identifier: MS-PL
// C interface of lumaidd.dll (sdk/include/lumaidd/lumaidd.h): struct_size
// handling of older (smaller) and newer (larger) caller structures, and
// argument validation. Every device call here has at least one invalid
// argument, so nothing is created and no elevation, driver or GPU is needed.

#include "lumaidd/lumaidd.h"
#include "test_assert.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

namespace {

constexpr std::uint8_t kFill = 0xcd;

// A caller structure compiled against a newer header: our structure followed
// by fields this DLL does not know.
template <class T>
struct Newer {
    T known;
    std::uint8_t unknown[32];
};

template <class T>
bool AllFill(const T& value, std::size_t from, std::size_t to)
{
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    for (std::size_t i = from; i < to; ++i)
        if (bytes[i] != kFill) return false;
    return true;
}

lumaidd_device_config InvalidDeviceConfig()
{
    lumaidd_device_config config{};
    config.struct_size = sizeof(config);
    config.instance_name = L"LumaIddUnitTest";
    config.width = 0; // Invalid: nothing is ever created.
    config.height = 1080;
    config.monitor_name = "UnitTest";
    config.timeout_ms = 1;
    return config;
}

int TestVersionAndStatusStrings()
{
    LUMAIDD_TEST_ASSERT(lumaidd_get_version() == LUMAIDD_VERSION);
    for (lumaidd_status s = LUMAIDD_E_BUFFER_TOO_SMALL; s <= LUMAIDD_FRAME; ++s) {
        const char* text = lumaidd_status_string(s);
        LUMAIDD_TEST_ASSERT(text && *text && std::string_view(text) != "unknown status");
    }
    for (const lumaidd_status s : {-17, 4, 1000, INT32_MIN, INT32_MAX}) {
        const char* text = lumaidd_status_string(s);
        LUMAIDD_TEST_ASSERT(text && std::string_view(text) == "unknown status");
    }
    return 0;
}

int TestDeviceCreateArguments()
{
    lumaidd_device* device = reinterpret_cast<lumaidd_device*>(std::uintptr_t{1});
    const auto config = InvalidDeviceConfig();
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(nullptr, &device, nullptr) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(&config, nullptr, nullptr) == LUMAIDD_E_INVALID_ARGUMENT);

    struct Case {
        const wchar_t* instance;
        std::uint32_t width, height;
        const char* monitor;
    };
    const std::wstring longName(33, L'A');
    const Case cases[]{
        {longName.c_str(), 1920, 1080, "UnitTest"},
        {L"Bad Name", 1920, 1080, "UnitTest"},
        {L"Bad.Name", 1920, 1080, "UnitTest"},
        {LR"(Bad\Name)", 1920, 1080, "UnitTest"},
        {L"LumaIddUnitTest", 1920, 1080, "ABCDEFGHIJKLMN"},
        {L"LumaIddUnitTest", 1920, 1080, "Tab\there"},
        {L"LumaIddUnitTest", 1920, 1080, "\x7f"},
        {L"LumaIddUnitTest", 0, 1080, "UnitTest"},
        {L"LumaIddUnitTest", 1920, 0, "UnitTest"},
        {L"LumaIddUnitTest", 16385, 1080, "UnitTest"},
        {L"LumaIddUnitTest", 1920, 16385, "UnitTest"},
        {nullptr, 0, 0, nullptr}, // Default names, invalid size.
        {L"", 16385, 16385, ""},
    };
    for (const auto& c : cases) {
        lumaidd_device_config bad = config;
        bad.instance_name = c.instance;
        bad.width = c.width;
        bad.height = c.height;
        bad.monitor_name = c.monitor;
        lumaidd_error error{};
        error.struct_size = sizeof(error);
        device = reinterpret_cast<lumaidd_device*>(std::uintptr_t{1});
        LUMAIDD_TEST_ASSERT(lumaidd_device_create(&bad, &device, &error) == LUMAIDD_E_INVALID_ARGUMENT);
        LUMAIDD_TEST_ASSERT(device == nullptr);
        LUMAIDD_TEST_ASSERT(error.struct_size == sizeof(error) && error.hresult == E_INVALIDARG && error.win32 == 0);
    }

    // Otherwise valid configurations with an invalid physical size.
    const std::uint32_t physical[][2]{{597, 0}, {0, 336}, {4096, 336}, {597, 4096}};
    for (const auto& p : physical) {
        lumaidd_device_config bad = config;
        bad.width = 1920;
        bad.physical_width_mm = p[0];
        bad.physical_height_mm = p[1];
        lumaidd_error error{};
        error.struct_size = sizeof(error);
        device = reinterpret_cast<lumaidd_device*>(std::uintptr_t{1});
        LUMAIDD_TEST_ASSERT(lumaidd_device_create(&bad, &device, &error) == LUMAIDD_E_INVALID_ARGUMENT);
        LUMAIDD_TEST_ASSERT(device == nullptr && error.hresult == E_INVALIDARG);
    }

    LUMAIDD_TEST_ASSERT(lumaidd_device_get_instance_id(nullptr, nullptr, 0, nullptr) == LUMAIDD_E_INVALID_ARGUMENT);
    lumaidd_device_close(nullptr);

    lumaidd_error error{};
    error.struct_size = sizeof(error);
    const std::wstring tooLong(33, L'z');
    for (const wchar_t* name : {tooLong.c_str(), L"Bad Name", LR"(SWD\LumaIddDriver\VirtualDisplay)"}) {
        error.hresult = 1;
        LUMAIDD_TEST_ASSERT(lumaidd_device_remove(name, 1, &error) == LUMAIDD_E_INVALID_ARGUMENT);
        LUMAIDD_TEST_ASSERT(error.hresult == E_INVALIDARG);
    }
    return 0;
}

// Input structures: a smaller struct_size leaves the missing fields at their
// zero defaults, a larger one ignores the unknown tail, and a struct_size
// smaller than the field itself is rejected.
int TestDeviceConfigStructSize()
{
    lumaidd_device* device = nullptr;
    lumaidd_error error{};
    error.struct_size = sizeof(error);

    for (const std::uint32_t size : {0u, 1u, 3u}) {
        auto config = InvalidDeviceConfig();
        config.struct_size = size;
        error.hresult = 1;
        LUMAIDD_TEST_ASSERT(lumaidd_device_create(&config, &device, &error) == LUMAIDD_E_INVALID_ARGUMENT);
        // Rejected before validation: no HRESULT from the device layer.
        LUMAIDD_TEST_ASSERT(error.hresult == 0 && device == nullptr);
    }

    // An older caller whose structure ends before width: width and height
    // read as 0 even though the memory after the structure holds a valid size.
    auto older = InvalidDeviceConfig();
    older.width = 1920;
    older.height = 1080;
    older.struct_size = static_cast<std::uint32_t>(offsetof(lumaidd_device_config, width));
    error.hresult = 1;
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(&older, &device, &error) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(error.hresult == E_INVALIDARG && device == nullptr);

    // A newer caller: the unknown tail is ignored and validation still runs.
    Newer<lumaidd_device_config> newer{};
    newer.known = InvalidDeviceConfig();
    newer.known.struct_size = sizeof(newer);
    std::memset(newer.unknown, 0xff, sizeof(newer.unknown));
    error.hresult = 1;
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(&newer.known, &device, &error) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(error.hresult == E_INVALIDARG && device == nullptr);
    return 0;
}

// Output structures: the DLL writes at most struct_size bytes, keeps the
// caller's struct_size, and writes nothing when struct_size is below 4.
int TestErrorStructSize()
{
    auto config = InvalidDeviceConfig();
    lumaidd_device* device = nullptr;

    lumaidd_error exact;
    std::memset(&exact, kFill, sizeof(exact));
    exact.struct_size = sizeof(exact);
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(&config, &device, &exact) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(exact.struct_size == sizeof(exact) && exact.hresult == E_INVALIDARG && exact.win32 == 0 &&
                        exact.resource_fault == 0 && exact.resource_detail == 0);

    // An older caller that only knows struct_size and hresult.
    lumaidd_error older;
    std::memset(&older, kFill, sizeof(older));
    constexpr auto olderSize = static_cast<std::uint32_t>(offsetof(lumaidd_error, win32));
    older.struct_size = olderSize;
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(&config, &device, &older) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(older.struct_size == olderSize && older.hresult == E_INVALIDARG);
    LUMAIDD_TEST_ASSERT(AllFill(older, olderSize, sizeof(older)));

    // Only struct_size.
    lumaidd_error minimal;
    std::memset(&minimal, kFill, sizeof(minimal));
    minimal.struct_size = sizeof(std::uint32_t);
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(&config, &device, &minimal) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(minimal.struct_size == sizeof(std::uint32_t));
    LUMAIDD_TEST_ASSERT(AllFill(minimal, sizeof(std::uint32_t), sizeof(minimal)));

    // Too small to hold struct_size itself: untouched, and the call still works.
    for (const std::uint32_t size : {0u, 3u}) {
        lumaidd_error tiny;
        std::memset(&tiny, kFill, sizeof(tiny));
        tiny.struct_size = size;
        LUMAIDD_TEST_ASSERT(lumaidd_device_create(&config, &device, &tiny) == LUMAIDD_E_INVALID_ARGUMENT);
        LUMAIDD_TEST_ASSERT(tiny.struct_size == size && AllFill(tiny, sizeof(std::uint32_t), sizeof(tiny)));
    }

    // A newer caller: our fields are written, the unknown tail is not, and
    // struct_size keeps the caller's value.
    Newer<lumaidd_error> newer;
    std::memset(&newer, kFill, sizeof(newer));
    newer.known.struct_size = sizeof(newer);
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(&config, &device, &newer.known) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(newer.known.struct_size == sizeof(newer) && newer.known.hresult == E_INVALIDARG &&
                        newer.known.win32 == 0 && newer.known.resource_fault == 0 && newer.known.resource_detail == 0);
    LUMAIDD_TEST_ASSERT(AllFill(newer, sizeof(lumaidd_error), sizeof(newer)));

    // NULL error is allowed.
    LUMAIDD_TEST_ASSERT(lumaidd_device_create(&config, &device, nullptr) == LUMAIDD_E_INVALID_ARGUMENT);
    return 0;
}

int TestInstanceIdFromName()
{
    constexpr std::wstring_view defaultId = LR"(SWD\LumaIddDriver\VirtualDisplay)";
    wchar_t buffer[64];
    std::size_t length = 0;
    for (const wchar_t* name : {static_cast<const wchar_t*>(nullptr), L""}) {
        LUMAIDD_TEST_ASSERT(lumaidd_instance_id_from_name(name, buffer, std::size(buffer), &length) == LUMAIDD_OK);
        LUMAIDD_TEST_ASSERT(length == defaultId.size() + 1 && std::wstring_view(buffer) == defaultId);
    }
    LUMAIDD_TEST_ASSERT(lumaidd_instance_id_from_name(L"Studio", buffer, std::size(buffer), &length) == LUMAIDD_OK);
    LUMAIDD_TEST_ASSERT(std::wstring_view(buffer) == LR"(SWD\LumaIddDriver\Studio)" && length == 25);

    // Size query and exact capacity.
    length = 0;
    LUMAIDD_TEST_ASSERT(lumaidd_instance_id_from_name(nullptr, nullptr, 0, &length) == LUMAIDD_E_BUFFER_TOO_SMALL);
    LUMAIDD_TEST_ASSERT(length == defaultId.size() + 1);
    std::wmemset(buffer, L'#', std::size(buffer));
    LUMAIDD_TEST_ASSERT(lumaidd_instance_id_from_name(nullptr, buffer, length - 1, &length) ==
                        LUMAIDD_E_BUFFER_TOO_SMALL);
    LUMAIDD_TEST_ASSERT(buffer[0] == L'#');
    LUMAIDD_TEST_ASSERT(lumaidd_instance_id_from_name(nullptr, buffer, length, nullptr) == LUMAIDD_OK);
    LUMAIDD_TEST_ASSERT(std::wstring_view(buffer) == defaultId && buffer[length] == L'#');

    const std::wstring tooLong(33, L'A');
    for (const wchar_t* name : {tooLong.c_str(), L"Bad Name", L"Bad.Name", LR"(SWD\LumaIddDriver\X)"}) {
        LUMAIDD_TEST_ASSERT(lumaidd_instance_id_from_name(name, buffer, std::size(buffer), &length) ==
                            LUMAIDD_E_INVALID_ARGUMENT);
    }
    return 0;
}

int TestClientConfigStructSize()
{
    lumaidd_client* client = reinterpret_cast<lumaidd_client*>(std::uintptr_t{1});
    lumaidd_client_config config{};
    config.struct_size = sizeof(config);
    LUMAIDD_TEST_ASSERT(lumaidd_client_create(nullptr, &client) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(lumaidd_client_create(&config, nullptr) == LUMAIDD_E_INVALID_ARGUMENT);
    for (const std::uint32_t size : {0u, 1u, 3u}) {
        config.struct_size = size;
        LUMAIDD_TEST_ASSERT(lumaidd_client_create(&config, &client) == LUMAIDD_E_INVALID_ARGUMENT);
    }

    config.struct_size = sizeof(config);
    config.frame_mode = 2; // Not a frame mode.
    client = reinterpret_cast<lumaidd_client*>(std::uintptr_t{1});
    LUMAIDD_TEST_ASSERT(lumaidd_client_create(&config, &client) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(client == nullptr);

    // An older caller without frame_mode: the invalid value after its
    // structure is not read, the default (CPU) is used.
    config.struct_size = sizeof(std::uint32_t);
    LUMAIDD_TEST_ASSERT(lumaidd_client_create(&config, &client) == LUMAIDD_OK && client);
    lumaidd_client_destroy(client);
    client = nullptr;

    // A newer caller with an unknown tail.
    Newer<lumaidd_client_config> newer;
    std::memset(&newer, 0xff, sizeof(newer));
    newer.known = {};
    newer.known.struct_size = sizeof(newer);
    newer.known.frame_mode = LUMAIDD_FRAME_MODE_CPU;
    LUMAIDD_TEST_ASSERT(lumaidd_client_create(&newer.known, &client) == LUMAIDD_OK && client);
    lumaidd_client_destroy(client);
    return 0;
}

int TestClientOutputStructSize()
{
    lumaidd_client_config config{};
    config.struct_size = sizeof(config);
    config.frame_mode = LUMAIDD_FRAME_MODE_CPU;
    lumaidd_client* client = nullptr;
    LUMAIDD_TEST_ASSERT(lumaidd_client_create(&config, &client) == LUMAIDD_OK && client);

    // Not connected: everything 0.
    lumaidd_client_info info;
    std::memset(&info, kFill, sizeof(info));
    info.struct_size = sizeof(info);
    const lumaidd_status exact = lumaidd_client_get_info(client, &info);

    lumaidd_client_info older;
    std::memset(&older, kFill, sizeof(older));
    constexpr auto olderSize = static_cast<std::uint32_t>(offsetof(lumaidd_client_info, driver_capabilities));
    older.struct_size = olderSize;
    const lumaidd_status smaller = lumaidd_client_get_info(client, &older);

    Newer<lumaidd_client_info> newer;
    std::memset(&newer, kFill, sizeof(newer));
    newer.known.struct_size = sizeof(newer);
    const lumaidd_status larger = lumaidd_client_get_info(client, &newer.known);

    lumaidd_client_info tiny{};
    tiny.struct_size = 3;
    const lumaidd_status rejected = lumaidd_client_get_info(client, &tiny);
    const lumaidd_status noInfo = lumaidd_client_get_info(client, nullptr);

    lumaidd_frame frame;
    std::memset(&frame, kFill, sizeof(frame));
    frame.struct_size = sizeof(frame);
    const lumaidd_status noFrame = lumaidd_client_get_frame(client, &frame);
    const bool frameUntouched = AllFill(frame, sizeof(std::uint32_t), sizeof(frame));
    frame.struct_size = 0;
    const lumaidd_status badFrame = lumaidd_client_get_frame(client, &frame);
    const lumaidd_status nullFrame = lumaidd_client_get_frame(client, nullptr);
    const lumaidd_status poll = lumaidd_client_poll(client, nullptr);
    void* const d3d = lumaidd_client_get_d3d11_device(client);
    lumaidd_client_destroy(client);

    LUMAIDD_TEST_ASSERT(exact == LUMAIDD_OK && info.struct_size == sizeof(info) && info.protocol_version == 0 &&
                        info.driver_capabilities == 0 && info.reconnects == 0);
    LUMAIDD_TEST_ASSERT(smaller == LUMAIDD_OK && older.struct_size == olderSize && older.protocol_version == 0);
    LUMAIDD_TEST_ASSERT(AllFill(older, olderSize, sizeof(older)));
    LUMAIDD_TEST_ASSERT(larger == LUMAIDD_OK && newer.known.struct_size == sizeof(newer) &&
                        newer.known.protocol_version == 0 && newer.known.reconnects == 0);
    LUMAIDD_TEST_ASSERT(AllFill(newer, sizeof(lumaidd_client_info), sizeof(newer)));
    LUMAIDD_TEST_ASSERT(rejected == LUMAIDD_E_INVALID_ARGUMENT && noInfo == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(noFrame == LUMAIDD_E_INVALID_STATE && frameUntouched);
    LUMAIDD_TEST_ASSERT(badFrame == LUMAIDD_E_INVALID_ARGUMENT && nullFrame == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(poll == LUMAIDD_E_INVALID_STATE);
    LUMAIDD_TEST_ASSERT(d3d == nullptr);
    return 0;
}

int TestClientArguments()
{
    lumaidd_error error{};
    error.struct_size = sizeof(error);
    LUMAIDD_TEST_ASSERT(lumaidd_client_connect(nullptr, LR"(SWD\LumaIddDriver\VirtualDisplay)", &error) ==
                        LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(lumaidd_client_poll(nullptr, &error) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(lumaidd_client_get_info(nullptr, nullptr) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(lumaidd_client_get_frame(nullptr, nullptr) == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(lumaidd_client_get_d3d11_device(nullptr) == nullptr);
    lumaidd_client_cancel(nullptr);
    lumaidd_client_destroy(nullptr);

    lumaidd_client_config config{};
    config.struct_size = sizeof(config);
    lumaidd_client* client = nullptr;
    LUMAIDD_TEST_ASSERT(lumaidd_client_create(&config, &client) == LUMAIDD_OK && client);
    // Instance IDs that are rejected before any pipe is opened.
    const lumaidd_status nullId = lumaidd_client_connect(client, nullptr, &error);
    const lumaidd_status emptyId = lumaidd_client_connect(client, L"", &error);
    const lumaidd_status badId = lumaidd_client_connect(client, L"VirtualDisplay", &error);
    const lumaidd_status badChar = lumaidd_client_connect(client, LR"(SWD\LumaIddDriver\Bad Name)", &error);
    lumaidd_client_destroy(client);
    LUMAIDD_TEST_ASSERT(nullId == LUMAIDD_E_INVALID_ARGUMENT && emptyId == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(badId == LUMAIDD_E_INVALID_ARGUMENT && badChar == LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(error.win32 == ERROR_INVALID_PARAMETER);
    return 0;
}

int TestDisplayArguments()
{
    constexpr wchar_t id[] = LR"(SWD\LumaIddDriver\VirtualDisplay)";
    wchar_t buffer[32];
    std::size_t length = 0;
    lumaidd_error error{};
    error.struct_size = sizeof(error);
    LUMAIDD_TEST_ASSERT(lumaidd_display_find(nullptr, buffer, std::size(buffer), &length, &error) ==
                        LUMAIDD_E_INVALID_ARGUMENT);
    LUMAIDD_TEST_ASSERT(lumaidd_display_apply_mode(nullptr, 1920, 1080, &error) == LUMAIDD_E_INVALID_ARGUMENT);
    for (const auto& [width, height] : {std::pair{0u, 1080u}, std::pair{1920u, 0u}, std::pair{16385u, 1080u}}) {
        LUMAIDD_TEST_ASSERT(lumaidd_display_apply_mode(id, width, height, &error) == LUMAIDD_E_INVALID_ARGUMENT);
        LUMAIDD_TEST_ASSERT(lumaidd_display_set_rotation(id, width, height, 90, &error) == LUMAIDD_E_INVALID_ARGUMENT);
    }
    LUMAIDD_TEST_ASSERT(lumaidd_display_set_rotation(nullptr, 1920, 1080, 90, &error) == LUMAIDD_E_INVALID_ARGUMENT);
    for (const std::uint32_t degrees : {1u, 45u, 89u, 360u, 0xffffffffu}) {
        LUMAIDD_TEST_ASSERT(lumaidd_display_set_rotation(id, 1920, 1080, degrees, &error) ==
                            LUMAIDD_E_INVALID_ARGUMENT);
    }
    return 0;
}

} // namespace

int main()
{
    LUMAIDD_TEST_ASSERT(TestVersionAndStatusStrings() == 0);
    LUMAIDD_TEST_ASSERT(TestDeviceCreateArguments() == 0);
    LUMAIDD_TEST_ASSERT(TestDeviceConfigStructSize() == 0);
    LUMAIDD_TEST_ASSERT(TestErrorStructSize() == 0);
    LUMAIDD_TEST_ASSERT(TestInstanceIdFromName() == 0);
    LUMAIDD_TEST_ASSERT(TestClientConfigStructSize() == 0);
    LUMAIDD_TEST_ASSERT(TestClientOutputStructSize() == 0);
    LUMAIDD_TEST_ASSERT(TestClientArguments() == 0);
    LUMAIDD_TEST_ASSERT(TestDisplayArguments() == 0);
    return 0;
}

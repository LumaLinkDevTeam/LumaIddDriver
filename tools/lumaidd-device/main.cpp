// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
//
// lumaidd-device: creates, finds, rotates and removes LumaIddDriver virtual
// displays from the command line. Built on lumaidd.dll.

#include <windows.h>

#include "lumaidd/lumaidd.hpp"

#include <cstdio>
#include <cwchar>
#include <string>
#include <string_view>

namespace {

HANDLE g_exit = nullptr;

BOOL WINAPI OnConsoleControl(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        SetEvent(g_exit);
        return TRUE;
    }
    return FALSE;
}

void Usage()
{
    std::fwprintf(stderr,
        L"Usage:\n"
        L"  lumaidd-device create --width W --height H [--name NAME] [--monitor-name TEXT]\n"
        L"                        [--physical-size WMMxHMM] [--persistent] [--apply-mode]\n"
        L"      Creates a virtual display. Without --persistent the display exists until\n"
        L"      Ctrl+C; with it the command returns and the display stays until 'remove'.\n"
        L"      --apply-mode makes sure the display is active with exactly W x H.\n"
        L"      --physical-size sets the image size in millimeters (each 1..4095), from\n"
        L"      which Windows recommends the scaling; default: a 96 DPI panel.\n"
        L"  lumaidd-device remove [--name NAME]\n"
        L"  lumaidd-device find [--name NAME]\n"
        L"  lumaidd-device rotate --width W --height H --degrees 0|90|180|270 [--name NAME]\n"
        L"\n"
        L"NAME is the instance name (default VirtualDisplay). create and remove require\n"
        L"an elevated command prompt.\n");
}

struct Options {
    std::wstring command;
    std::wstring name;
    std::string monitorName;
    uint32_t width = 0, height = 0, degrees = 0;
    uint32_t physicalWidthMm = 0, physicalHeightMm = 0;
    bool hasDegrees = false, persistent = false, applyMode = false;
};

bool ParseNumber(const wchar_t* text, uint32_t& value)
{
    if (!text || !*text) return false;
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(text, &end, 10);
    if (*end != L'\0' || parsed > 0xffffffffUL) return false;
    value = static_cast<uint32_t>(parsed);
    return true;
}

bool Parse(int argc, wchar_t** argv, Options& options)
{
    if (argc < 2) return false;
    options.command = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::wstring_view arg = argv[i];
        const wchar_t* value = i + 1 < argc ? argv[i + 1] : nullptr;
        if (arg == L"--width") {
            if (!ParseNumber(value, options.width)) return false;
            ++i;
        } else if (arg == L"--height") {
            if (!ParseNumber(value, options.height)) return false;
            ++i;
        } else if (arg == L"--degrees") {
            if (!ParseNumber(value, options.degrees)) return false;
            options.hasDegrees = true;
            ++i;
        } else if (arg == L"--name") {
            if (!value) return false;
            options.name = value;
            ++i;
        } else if (arg == L"--monitor-name") {
            if (!value) return false;
            for (const wchar_t* p = value; *p; ++p) {
                if (*p > 0x7f) return false;
                options.monitorName.push_back(static_cast<char>(*p));
            }
            ++i;
        } else if (arg == L"--physical-size") {
            if (!value) return false;
            const std::wstring_view size = value;
            const auto x = size.find(L'x');
            if (x == std::wstring_view::npos) return false;
            const std::wstring width(size.substr(0, x));
            const std::wstring height(size.substr(x + 1));
            if (!ParseNumber(width.c_str(), options.physicalWidthMm) ||
                !ParseNumber(height.c_str(), options.physicalHeightMm)) {
                return false;
            }
            ++i;
        } else if (arg == L"--persistent") {
            options.persistent = true;
        } else if (arg == L"--apply-mode") {
            options.applyMode = true;
        } else {
            return false;
        }
    }
    return true;
}

int Fail(const wchar_t* what, lumaidd_status status, const lumaidd_error& error)
{
    std::fwprintf(stderr, L"%ls failed: %hs (status %d, HRESULT 0x%08lX, Win32 %lu).\n", what,
        lumaidd_status_string(status), status, static_cast<unsigned long>(error.hresult),
        static_cast<unsigned long>(error.win32));
    return 1;
}

std::wstring InstanceId(const std::wstring& name)
{
    size_t length = 0;
    lumaidd_instance_id_from_name(name.c_str(), nullptr, 0, &length);
    std::wstring id(length, L'\0');
    if (length == 0 || !lumaidd::Succeeded(lumaidd_instance_id_from_name(name.c_str(), id.data(), id.size(), &length)))
        return {};
    id.resize(length - 1);
    return id;
}

int Create(const Options& options)
{
    lumaidd_error error{sizeof(error)};
    lumaidd::Device device;
    lumaidd::Device::Options settings;
    settings.instanceName = options.name;
    settings.width = options.width;
    settings.height = options.height;
    settings.monitorName = options.monitorName;
    settings.physicalWidthMm = options.physicalWidthMm;
    settings.physicalHeightMm = options.physicalHeightMm;
    settings.persistent = options.persistent;
    lumaidd_status status = lumaidd::Device::Create(settings, device, &error);
    if (!lumaidd::Succeeded(status)) return Fail(L"Creating the virtual display", status, error);
    const std::wstring id = device.InstanceId();
    std::wprintf(L"Created %ls (%ux%u @ 60 Hz).\n", id.c_str(), options.width, options.height);

    if (options.applyMode) {
        status = lumaidd_display_apply_mode(id.c_str(), options.width, options.height, &error);
        if (!lumaidd::Succeeded(status)) {
            Fail(L"Applying the display mode", status, error);
        } else {
            std::wprintf(L"The display is active with %ux%u.\n", options.width, options.height);
        }
    }
    if (options.persistent) {
        std::wprintf(L"The display stays until: lumaidd-device remove%ls%ls\n",
            options.name.empty() ? L"" : L" --name ", options.name.c_str());
        return 0;
    }
    std::wprintf(L"Press Ctrl+C to remove the display.\n");
    WaitForSingleObject(g_exit, INFINITE);
    std::wprintf(L"Removing the display.\n");
    return 0;
}

int Remove(const Options& options)
{
    lumaidd_error error{sizeof(error)};
    const lumaidd_status status = lumaidd_device_remove(options.name.c_str(), 0, &error);
    if (!lumaidd::Succeeded(status)) return Fail(L"Removing the virtual display", status, error);
    std::wprintf(L"Removed %ls.\n", InstanceId(options.name).c_str());
    return 0;
}

int Find(const Options& options)
{
    const std::wstring id = InstanceId(options.name);
    lumaidd_error error{sizeof(error)};
    wchar_t name[64]{};
    size_t length = 0;
    const lumaidd_status status = lumaidd_display_find(id.c_str(), name, std::size(name), &length, &error);
    if (!lumaidd::Succeeded(status)) return Fail(L"Finding the display", status, error);
    std::wprintf(L"%ls is active as %ls.\n", id.c_str(), name);
    return 0;
}

int Rotate(const Options& options)
{
    const std::wstring id = InstanceId(options.name);
    lumaidd_error error{sizeof(error)};
    const lumaidd_status status =
        lumaidd_display_set_rotation(id.c_str(), options.width, options.height, options.degrees, &error);
    if (!lumaidd::Succeeded(status)) return Fail(L"Rotating the display", status, error);
    std::wprintf(L"Rotated %ls to %u degrees.\n", id.c_str(), options.degrees);
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    Options options;
    if (!Parse(argc, argv, options)) {
        Usage();
        return 2;
    }
    g_exit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_exit || !SetConsoleCtrlHandler(OnConsoleControl, TRUE)) {
        std::fwprintf(stderr, L"Console setup failed (Win32 %lu).\n", GetLastError());
        return 1;
    }
    if (options.command == L"create" && options.width && options.height) return Create(options);
    if (options.command == L"remove") return Remove(options);
    if (options.command == L"find") return Find(options);
    if (options.command == L"rotate" && options.width && options.height && options.hasDegrees) return Rotate(options);
    Usage();
    return 2;
}

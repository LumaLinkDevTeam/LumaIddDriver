// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
//
// lumaidd.hpp - header-only C++ RAII wrappers over the C interface of
// lumaidd.dll (lumaidd.h). Link against lumaidd.lib.
#pragma once

#include "lumaidd.h"

#include <memory>
#include <string>
#include <string_view>

namespace lumaidd {

struct DeviceDeleter {
    void operator()(lumaidd_device* device) const noexcept { lumaidd_device_close(device); }
};
struct ClientDeleter {
    void operator()(lumaidd_client* client) const noexcept { lumaidd_client_destroy(client); }
};
using DeviceHandle = std::unique_ptr<lumaidd_device, DeviceDeleter>;
using ClientHandle = std::unique_ptr<lumaidd_client, ClientDeleter>;

inline bool Succeeded(lumaidd_status status) noexcept { return status >= 0; }

// A virtual display. Removed on destruction unless created persistent.
class Device {
public:
    struct Options {
        std::wstring_view instanceName; // Empty: "VirtualDisplay".
        uint32_t width = 0, height = 0;
        std::string_view monitorName;   // Empty: "LumaIdd".
        // Physical image size in millimeters; both 0: a 96 DPI panel.
        uint32_t physicalWidthMm = 0, physicalHeightMm = 0;
        bool persistent = false;
        uint32_t timeoutMs = 0;         // 0: 10 seconds.
    };

    static lumaidd_status Create(const Options& options, Device& device, lumaidd_error* error = nullptr)
    {
        // The C interface takes NUL-terminated strings.
        const std::wstring instanceName(options.instanceName);
        const std::string monitorName(options.monitorName);
        lumaidd_device_config config{};
        config.struct_size = sizeof(config);
        config.instance_name = instanceName.c_str();
        config.width = options.width;
        config.height = options.height;
        config.monitor_name = monitorName.c_str();
        config.flags = options.persistent ? LUMAIDD_DEVICE_PERSISTENT : 0u;
        config.timeout_ms = options.timeoutMs;
        config.physical_width_mm = options.physicalWidthMm;
        config.physical_height_mm = options.physicalHeightMm;
        lumaidd_device* raw = nullptr;
        const lumaidd_status status = lumaidd_device_create(&config, &raw, error);
        device.m_handle.reset(raw);
        return status;
    }

    explicit operator bool() const noexcept { return m_handle != nullptr; }
    lumaidd_device* get() const noexcept { return m_handle.get(); }

    std::wstring InstanceId() const
    {
        size_t length = 0;
        lumaidd_device_get_instance_id(m_handle.get(), nullptr, 0, &length);
        std::wstring id(length, L'\0');
        if (length == 0 || !Succeeded(lumaidd_device_get_instance_id(m_handle.get(), id.data(), id.size(), &length)))
            return {};
        id.resize(length - 1);
        return id;
    }

private:
    DeviceHandle m_handle;
};

// A frame client. Use from one thread; Cancel may be called from any thread.
class Client {
public:
    static lumaidd_status Create(const lumaidd_client_config& config, Client& client)
    {
        lumaidd_client* raw = nullptr;
        const lumaidd_status status = lumaidd_client_create(&config, &raw);
        client.m_handle.reset(raw);
        return status;
    }

    static lumaidd_client_config CpuConfig() noexcept
    {
        lumaidd_client_config config{};
        config.struct_size = sizeof(config);
        config.frame_mode = LUMAIDD_FRAME_MODE_CPU;
        return config;
    }

    explicit operator bool() const noexcept { return m_handle != nullptr; }
    lumaidd_client* get() const noexcept { return m_handle.get(); }

    lumaidd_status Connect(const std::wstring& instanceId, lumaidd_error* error = nullptr) noexcept
    {
        return lumaidd_client_connect(m_handle.get(), instanceId.c_str(), error);
    }
    lumaidd_status Poll(lumaidd_error* error = nullptr) noexcept { return lumaidd_client_poll(m_handle.get(), error); }
    lumaidd_status Frame(lumaidd_frame& frame) noexcept
    {
        frame = {};
        frame.struct_size = sizeof(frame);
        return lumaidd_client_get_frame(m_handle.get(), &frame);
    }
    void Cancel() noexcept { lumaidd_client_cancel(m_handle.get()); }

private:
    ClientHandle m_handle;
};

} // namespace lumaidd

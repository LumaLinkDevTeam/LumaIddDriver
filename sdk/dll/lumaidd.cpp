// SPDX-License-Identifier: MS-PL
// Copyright (c) 2026 LumaLinkDevTeam
// C ABI of lumaidd.dll: a thin layer over the lumaidd::client C++ library.

#include "lumaidd/lumaidd.h"

#include "lumaidd/client/device.hpp"
#include "lumaidd/client/display.hpp"
#include "lumaidd/client/frame_client.hpp"
#include "lumaidd/protocol/device_contract.h"

#include <chrono>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>
#include <stop_token>
#include <string>
#include <string_view>

using namespace lumaidd::client;

struct lumaidd_device {
    std::unique_ptr<VirtualDisplay> display;
};

struct lumaidd_client {
    explicit lumaidd_client(const FrameReceiverConfig& config) noexcept : receiver(config), client(receiver) {}
    std::stop_source stop;
    FrameReceiver receiver; // Declared before the client, which must be destroyed first.
    FrameClient client;
    FrameMode mode{};
};

namespace {

// Copies the beginning of a caller structure that may be older (smaller) or
// newer (larger) than ours. Unknown trailing fields of a newer caller are ignored.
template <class T>
bool ReadStruct(const T* in, T& out) noexcept
{
    out = {};
    if (!in || in->struct_size < sizeof(std::uint32_t)) return false;
    const std::size_t size = in->struct_size < sizeof(T) ? in->struct_size : sizeof(T);
    std::memcpy(&out, in, size);
    out.struct_size = sizeof(T);
    return true;
}

template <class T>
bool WritableStruct(const T* out) noexcept
{
    return out && out->struct_size >= sizeof(std::uint32_t);
}

// Writes as much of 'value' as the caller's struct_size allows.
template <class T>
void WriteStruct(T* out, T value) noexcept
{
    const std::size_t size = out->struct_size < sizeof(T) ? out->struct_size : sizeof(T);
    value.struct_size = out->struct_size;
    std::memcpy(out, &value, size);
}

void SetError(lumaidd_error* error, std::int32_t hresult, std::uint32_t win32 = 0, std::int32_t fault = 0,
              std::uint32_t detail = 0) noexcept
{
    if (!WritableStruct(error)) return;
    lumaidd_error value{};
    value.hresult = hresult;
    value.win32 = win32;
    value.resource_fault = fault;
    value.resource_detail = detail;
    WriteStruct(error, value);
}

std::wstring_view View(const wchar_t* text) noexcept
{
    return text ? std::wstring_view{text} : std::wstring_view{};
}

lumaidd_status CopyOut(std::wstring_view text, wchar_t* buffer, std::size_t capacity, std::size_t* length) noexcept
{
    const std::size_t needed = text.size() + 1;
    if (length) *length = needed;
    if (!buffer || capacity < needed) return LUMAIDD_E_BUFFER_TOO_SMALL;
    std::wmemcpy(buffer, text.data(), text.size());
    buffer[text.size()] = L'\0';
    return LUMAIDD_OK;
}

lumaidd_status FromDevice(DeviceResult result, lumaidd_error* error) noexcept
{
    SetError(error, result.hr);
    switch (result.status) {
    case DeviceStatus::Ok: return LUMAIDD_OK;
    case DeviceStatus::InvalidArgument: return LUMAIDD_E_INVALID_ARGUMENT;
    case DeviceStatus::AccessDenied: return LUMAIDD_E_ACCESS_DENIED;
    case DeviceStatus::Timeout: return LUMAIDD_E_TIMEOUT;
    default: return LUMAIDD_E_SYSTEM;
    }
}

lumaidd_status FromClient(const ClientResult& result, lumaidd_error* error) noexcept
{
    SetError(error, 0, result.win32, static_cast<std::int32_t>(result.resource.fault), result.resource.detail);
    switch (result.status) {
    case ClientStatus::Ready: return LUMAIDD_READY;
    case ClientStatus::Idle: return LUMAIDD_IDLE;
    case ClientStatus::Completed: return LUMAIDD_FRAME;
    case ClientStatus::Stopped: return LUMAIDD_E_CANCELLED;
    case ClientStatus::InvalidState: return LUMAIDD_E_INVALID_STATE;
    case ClientStatus::InvalidInstance: return LUMAIDD_E_INVALID_ARGUMENT;
    case ClientStatus::UntrustedOwner: return LUMAIDD_E_UNTRUSTED_OWNER;
    case ClientStatus::ProtocolError: return LUMAIDD_E_PROTOCOL;
    case ClientStatus::VersionMismatch: return LUMAIDD_E_VERSION_MISMATCH;
    case ClientStatus::ResourceError: return LUMAIDD_E_RESOURCE;
    case ClientStatus::Disconnected: return LUMAIDD_E_DISCONNECTED;
    case ClientStatus::Timeout: return LUMAIDD_E_TIMEOUT;
    case ClientStatus::ReconnectLimit: return LUMAIDD_E_RECONNECT_LIMIT;
    default: return LUMAIDD_E_SYSTEM;
    }
}

lumaidd_status FromSelection(const SelectionResult& result, lumaidd_error* error) noexcept
{
    SetError(error, 0, static_cast<std::uint32_t>(result.nativeCode));
    switch (result.code) {
    case SelectionCode::Ok: return LUMAIDD_OK;
    case SelectionCode::Cancelled: return LUMAIDD_E_CANCELLED;
    case SelectionCode::InactiveTimeout: return LUMAIDD_E_NOT_FOUND;
    case SelectionCode::SelectionTimeout:
    case SelectionCode::ConfirmationTimeout: return LUMAIDD_E_TIMEOUT;
    case SelectionCode::QueryFailed:
    case SelectionCode::WaitFailed: return LUMAIDD_E_SYSTEM;
    default: return LUMAIDD_E_DISPLAY;
    }
}

lumaidd_status FromRotation(const RotationResult& result, lumaidd_error* error) noexcept
{
    SetError(error, 0, static_cast<std::uint32_t>(result.nativeCode));
    switch (result.code) {
    case RotationCode::Ok: return LUMAIDD_OK;
    case RotationCode::InvalidArgument: return LUMAIDD_E_INVALID_ARGUMENT;
    case RotationCode::NotFound: return LUMAIDD_E_NOT_FOUND;
    case RotationCode::Cancelled: return LUMAIDD_E_CANCELLED;
    case RotationCode::LookupFailed:
    case RotationCode::ReadFailed:
    case RotationCode::WaitFailed: return LUMAIDD_E_SYSTEM;
    default: return LUMAIDD_E_DISPLAY;
    }
}

} // namespace

extern "C" {

LUMAIDD_API uint32_t lumaidd_get_version(void)
{
    return LUMAIDD_VERSION;
}

LUMAIDD_API const char* lumaidd_status_string(lumaidd_status status)
{
    switch (status) {
    case LUMAIDD_OK: return "ok";
    case LUMAIDD_IDLE: return "no new frame";
    case LUMAIDD_READY: return "ready";
    case LUMAIDD_FRAME: return "new frame";
    case LUMAIDD_E_INVALID_ARGUMENT: return "invalid argument";
    case LUMAIDD_E_ACCESS_DENIED: return "access denied (elevation required)";
    case LUMAIDD_E_TIMEOUT: return "timeout";
    case LUMAIDD_E_SYSTEM: return "system error";
    case LUMAIDD_E_OUT_OF_MEMORY: return "out of memory";
    case LUMAIDD_E_INVALID_STATE: return "invalid state";
    case LUMAIDD_E_UNTRUSTED_OWNER: return "the Frame Pipe is not owned by the driver";
    case LUMAIDD_E_PROTOCOL: return "protocol error";
    case LUMAIDD_E_VERSION_MISMATCH: return "no common protocol version";
    case LUMAIDD_E_RESOURCE: return "shared texture error";
    case LUMAIDD_E_DISCONNECTED: return "disconnected";
    case LUMAIDD_E_RECONNECT_LIMIT: return "reconnect limit reached";
    case LUMAIDD_E_CANCELLED: return "cancelled";
    case LUMAIDD_E_NOT_FOUND: return "display not found";
    case LUMAIDD_E_DISPLAY: return "display configuration error";
    case LUMAIDD_E_BUFFER_TOO_SMALL: return "buffer too small";
    default: return "unknown status";
    }
}

LUMAIDD_API lumaidd_status lumaidd_device_create(const lumaidd_device_config* config, lumaidd_device** device,
                                                 lumaidd_error* error)
{
    SetError(error, 0);
    lumaidd_device_config in;
    if (!device || !ReadStruct(config, in)) return LUMAIDD_E_INVALID_ARGUMENT;
    *device = nullptr;
    VirtualDisplayConfig settings;
    settings.instanceName = View(in.instance_name);
    settings.width = in.width;
    settings.height = in.height;
    settings.monitorName = in.monitor_name ? std::string_view{in.monitor_name} : std::string_view{};
    settings.physicalWidthMm = in.physical_width_mm;
    settings.physicalHeightMm = in.physical_height_mm;
    settings.persistent = (in.flags & LUMAIDD_DEVICE_PERSISTENT) != 0;
    if (in.timeout_ms != 0) settings.timeout = std::chrono::milliseconds{in.timeout_ms};
    auto handle = std::unique_ptr<lumaidd_device>(new (std::nothrow) lumaidd_device);
    if (!handle) return LUMAIDD_E_OUT_OF_MEMORY;
    const lumaidd_status status = FromDevice(VirtualDisplay::Create(settings, handle->display), error);
    if (status == LUMAIDD_OK) *device = handle.release();
    return status;
}

LUMAIDD_API lumaidd_status lumaidd_device_get_instance_id(const lumaidd_device* device, wchar_t* buffer,
                                                          size_t capacity, size_t* length)
{
    if (!device || !device->display) return LUMAIDD_E_INVALID_ARGUMENT;
    return CopyOut(device->display->InstanceId(), buffer, capacity, length);
}

LUMAIDD_API void lumaidd_device_close(lumaidd_device* device)
{
    delete device;
}

LUMAIDD_API lumaidd_status lumaidd_device_remove(const wchar_t* instance_name, uint32_t timeout_ms,
                                                 lumaidd_error* error)
{
    SetError(error, 0);
    const auto timeout = std::chrono::milliseconds{timeout_ms ? timeout_ms : 10000};
    return FromDevice(RemoveVirtualDisplay(View(instance_name), timeout), error);
}

LUMAIDD_API lumaidd_status lumaidd_instance_id_from_name(const wchar_t* instance_name, wchar_t* buffer,
                                                         size_t capacity, size_t* length)
{
    const std::wstring_view name = View(instance_name);
    if (!name.empty() && !lumaidd::protocol::IsValidInstanceName(name)) return LUMAIDD_E_INVALID_ARGUMENT;
    try {
        return CopyOut(VirtualDisplayInstanceId(name), buffer, capacity, length);
    } catch (...) {
        return LUMAIDD_E_OUT_OF_MEMORY;
    }
}

LUMAIDD_API lumaidd_status lumaidd_client_create(const lumaidd_client_config* config, lumaidd_client** client)
{
    lumaidd_client_config in;
    if (!client || !ReadStruct(config, in)) return LUMAIDD_E_INVALID_ARGUMENT;
    *client = nullptr;
    if (in.frame_mode != LUMAIDD_FRAME_MODE_CPU && in.frame_mode != LUMAIDD_FRAME_MODE_GPU) {
        return LUMAIDD_E_INVALID_ARGUMENT;
    }
    FrameReceiverConfig settings;
    settings.width = in.width;
    settings.height = in.height;
    settings.adapter = {in.adapter_luid_low, in.adapter_luid_high};
    settings.mode = in.frame_mode == LUMAIDD_FRAME_MODE_GPU ? FrameMode::Gpu : FrameMode::Cpu;
    settings.device = settings.mode == FrameMode::Gpu ? static_cast<ID3D11Device*>(in.d3d11_device) : nullptr;
    auto* created = new (std::nothrow) lumaidd_client(settings);
    if (!created) return LUMAIDD_E_OUT_OF_MEMORY;
    created->mode = settings.mode;
    *client = created;
    return LUMAIDD_OK;
}

LUMAIDD_API lumaidd_status lumaidd_client_connect(lumaidd_client* client, const wchar_t* instance_id,
                                                  lumaidd_error* error)
{
    SetError(error, 0);
    if (!client || !instance_id) return LUMAIDD_E_INVALID_ARGUMENT;
    return FromClient(client->client.Connect(instance_id, client->stop.get_token()), error);
}

LUMAIDD_API lumaidd_status lumaidd_client_poll(lumaidd_client* client, lumaidd_error* error)
{
    SetError(error, 0);
    if (!client) return LUMAIDD_E_INVALID_ARGUMENT;
    return FromClient(client->client.Poll(), error);
}

LUMAIDD_API lumaidd_status lumaidd_client_get_frame(lumaidd_client* client, lumaidd_frame* frame)
{
    if (!client || !WritableStruct(frame)) return LUMAIDD_E_INVALID_ARGUMENT;
    lumaidd_frame value{};
    value.generation = client->receiver.Diagnostics().generation;
    if (client->mode == FrameMode::Gpu) {
        const GpuFrameView view = client->receiver.LatestGpuFrame();
        if (!view.texture) return LUMAIDD_E_INVALID_STATE;
        value.width = view.width;
        value.height = view.height;
        value.dxgi_format = view.dxgiFormat;
        value.d3d11_texture = view.texture;
    } else {
        const CpuFrameView view = client->receiver.LatestCpuFrame();
        if (view.bytes.empty()) return LUMAIDD_E_INVALID_STATE;
        value.width = view.width;
        value.height = view.height;
        value.dxgi_format = view.dxgiFormat;
        value.pixels = view.bytes.data();
        value.stride = view.stride;
    }
    WriteStruct(frame, value);
    return LUMAIDD_OK;
}

LUMAIDD_API void* lumaidd_client_get_d3d11_device(lumaidd_client* client)
{
    return client ? client->receiver.Device() : nullptr;
}

LUMAIDD_API lumaidd_status lumaidd_client_get_info(lumaidd_client* client, lumaidd_client_info* info)
{
    if (!client || !WritableStruct(info)) return LUMAIDD_E_INVALID_ARGUMENT;
    const ClientDiagnostics diagnostics = client->client.Diagnostics();
    lumaidd_client_info value{};
    value.protocol_version = diagnostics.protocolVersion;
    value.driver_capabilities = diagnostics.driverCapabilities;
    value.reconnects = diagnostics.reconnects;
    WriteStruct(info, value);
    return LUMAIDD_OK;
}

LUMAIDD_API void lumaidd_client_cancel(lumaidd_client* client)
{
    if (client) client->stop.request_stop();
}

LUMAIDD_API void lumaidd_client_destroy(lumaidd_client* client)
{
    if (!client) return;
    client->client.Stop();
    delete client;
}

LUMAIDD_API lumaidd_status lumaidd_display_find(const wchar_t* instance_id, wchar_t* buffer, size_t capacity,
                                                size_t* length, lumaidd_error* error)
{
    SetError(error, 0);
    if (!instance_id) return LUMAIDD_E_INVALID_ARGUMENT;
    std::wstring name;
    const lumaidd_status status = FromSelection(FindDisplay(instance_id, name), error);
    if (status != LUMAIDD_OK) return status;
    return CopyOut(name, buffer, capacity, length);
}

LUMAIDD_API lumaidd_status lumaidd_display_apply_mode(const wchar_t* instance_id, uint32_t width, uint32_t height,
                                                      lumaidd_error* error)
{
    SetError(error, 0);
    if (!instance_id || !lumaidd::protocol::IsValidModeSize(width, height)) return LUMAIDD_E_INVALID_ARGUMENT;
    return FromSelection(SelectDisplayMode(instance_id, width, height, std::stop_token{}), error);
}

LUMAIDD_API lumaidd_status lumaidd_display_set_rotation(const wchar_t* instance_id, uint32_t width, uint32_t height,
                                                        uint32_t degrees, lumaidd_error* error)
{
    SetError(error, 0);
    const auto rotation = RotationFromDegrees(degrees);
    if (!instance_id || !rotation || !lumaidd::protocol::IsValidModeSize(width, height)) {
        return LUMAIDD_E_INVALID_ARGUMENT;
    }
    return FromRotation(SetDisplayRotation(instance_id, width, height, *rotation, std::stop_token{}), error);
}

} // extern "C"

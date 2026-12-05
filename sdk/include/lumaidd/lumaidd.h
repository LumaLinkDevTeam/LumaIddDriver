/* SPDX-License-Identifier: MS-PL
 * Copyright (c) 2026 LumaLinkDevTeam
 *
 * lumaidd.h - C interface of lumaidd.dll, the LumaIddDriver SDK.
 *
 * Three groups of functions:
 *   lumaidd_device_*   create and remove virtual displays (requires elevation),
 *   lumaidd_client_*   receive the frames of a virtual display,
 *   lumaidd_display_*  find a virtual display and set its mode or rotation.
 *
 * ABI rules: all functions use the C calling convention of the platform
 * (__cdecl on x64) and never throw. Structures passed in start with
 * struct_size, which the caller sets to sizeof the structure it was compiled
 * with; newer versions only append fields. Strings are NUL-terminated; wide
 * strings are UTF-16. See docs/sdk.md.
 */
#ifndef LUMAIDD_H
#define LUMAIDD_H

#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#ifdef LUMAIDD_BUILDING_DLL
#define LUMAIDD_API __declspec(dllexport)
#else
#define LUMAIDD_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Version of this header: major.minor.patch packed as (major << 16) | (minor << 8) | patch. */
#define LUMAIDD_VERSION_MAJOR 0
#define LUMAIDD_VERSION_MINOR 1
#define LUMAIDD_VERSION_PATCH 0
#define LUMAIDD_VERSION ((LUMAIDD_VERSION_MAJOR << 16) | (LUMAIDD_VERSION_MINOR << 8) | LUMAIDD_VERSION_PATCH)

/* Version of the loaded DLL, same packing as LUMAIDD_VERSION. */
LUMAIDD_API uint32_t lumaidd_get_version(void);

/* ------------------------------------------------------------------------
 * Status codes. Non-negative values are successes, negative values errors.
 * ------------------------------------------------------------------------ */
typedef int32_t lumaidd_status;

#define LUMAIDD_OK                    0
#define LUMAIDD_IDLE                  1  /* lumaidd_client_poll: no new frame (normal for a static desktop). */
#define LUMAIDD_READY                 2  /* lumaidd_client_connect/poll: a new resource generation is open. */
#define LUMAIDD_FRAME                 3  /* lumaidd_client_poll: a new frame is available. */

#define LUMAIDD_E_INVALID_ARGUMENT   -1
#define LUMAIDD_E_ACCESS_DENIED      -2  /* Device functions: the caller is not elevated. */
#define LUMAIDD_E_TIMEOUT            -3
#define LUMAIDD_E_SYSTEM             -4  /* A Windows call failed; see lumaidd_error. */
#define LUMAIDD_E_OUT_OF_MEMORY      -5
#define LUMAIDD_E_INVALID_STATE      -6  /* Call order violated, or no frame available. */
#define LUMAIDD_E_UNTRUSTED_OWNER    -7  /* The Frame Pipe is not owned by the driver host. */
#define LUMAIDD_E_PROTOCOL           -8
#define LUMAIDD_E_VERSION_MISMATCH   -9  /* No common protocol version with the driver. */
#define LUMAIDD_E_RESOURCE          -10  /* Opening or reading the shared textures failed. */
#define LUMAIDD_E_DISCONNECTED      -11
#define LUMAIDD_E_RECONNECT_LIMIT   -12  /* Reconnecting failed repeatedly; connect again. */
#define LUMAIDD_E_CANCELLED         -13  /* lumaidd_client_cancel was called. */
#define LUMAIDD_E_NOT_FOUND         -14  /* Display functions: the device has no active display. */
#define LUMAIDD_E_DISPLAY           -15  /* Display functions: Windows rejected the change. */
#define LUMAIDD_E_BUFFER_TOO_SMALL  -16

/* Short English description of a status code; never NULL. */
LUMAIDD_API const char* lumaidd_status_string(lumaidd_status status);

/* Optional error details. Pass NULL if not needed. */
typedef struct lumaidd_error {
    uint32_t struct_size;
    int32_t hresult;          /* HRESULT of the failing Windows call, or 0. */
    uint32_t win32;           /* Win32 error code, or 0. */
    int32_t resource_fault;   /* Client functions: internal resource fault class, or 0. */
    uint32_t resource_detail; /* Client functions: original HRESULT of the resource fault, or 0. */
} lumaidd_error;

/* ------------------------------------------------------------------------
 * Virtual displays. Creating or removing one requires an elevated process
 * (administrator) or a service; otherwise LUMAIDD_E_ACCESS_DENIED.
 * ------------------------------------------------------------------------ */
typedef struct lumaidd_device lumaidd_device;

/* The device stays after lumaidd_device_close and process exit, until
 * lumaidd_device_remove. */
#define LUMAIDD_DEVICE_PERSISTENT 0x1u

typedef struct lumaidd_device_config {
    uint32_t struct_size;
    /* Last part of the device instance ID: letters, digits, '-' and '_', at
     * most 32 characters. NULL or empty uses "VirtualDisplay". */
    const wchar_t* instance_name;
    /* The monitor's only mode, each side 1..16384 pixels, 60 Hz. */
    uint32_t width;
    uint32_t height;
    /* Name shown in Windows display settings: printable ASCII, at most 13
     * characters. NULL or empty uses "LumaIdd". */
    const char* monitor_name;
    uint32_t flags;      /* LUMAIDD_DEVICE_* */
    uint32_t timeout_ms; /* 0 uses 10000. */
    /* Physical image size in millimeters, each 1..4095. Windows derives the
     * DPI and the recommended scaling from it. Both 0 uses the size of a 96
     * DPI panel; see docs/device-creation.md. */
    uint32_t physical_width_mm;
    uint32_t physical_height_mm;
} lumaidd_device_config;

LUMAIDD_API lumaidd_status lumaidd_device_create(const lumaidd_device_config* config, lumaidd_device** device,
                                                 lumaidd_error* error);

/* Copies the full device instance ID (e.g. SWD\LumaIddDriver\VirtualDisplay)
 * into buffer. *length receives the number of characters including the NUL;
 * LUMAIDD_E_BUFFER_TOO_SMALL if capacity is smaller. */
LUMAIDD_API lumaidd_status lumaidd_device_get_instance_id(const lumaidd_device* device, wchar_t* buffer,
                                                          size_t capacity, size_t* length);

/* Releases the handle. Removes the device unless it was created with
 * LUMAIDD_DEVICE_PERSISTENT. NULL is ignored. */
LUMAIDD_API void lumaidd_device_close(lumaidd_device* device);

/* Removes a persistent device by instance name (NULL: the default name). */
LUMAIDD_API lumaidd_status lumaidd_device_remove(const wchar_t* instance_name, uint32_t timeout_ms,
                                                 lumaidd_error* error);

/* Full device instance ID for an instance name, without creating anything. */
LUMAIDD_API lumaidd_status lumaidd_instance_id_from_name(const wchar_t* instance_name, wchar_t* buffer,
                                                         size_t capacity, size_t* length);

/* ------------------------------------------------------------------------
 * Frame client. Any process in the active console session may connect,
 * elevated or not. A client is used by one thread at a time, except
 * lumaidd_client_cancel, which may be called from any thread.
 * ------------------------------------------------------------------------ */
typedef struct lumaidd_client lumaidd_client;

#define LUMAIDD_FRAME_MODE_CPU 0 /* Frames are copied to system memory. */
#define LUMAIDD_FRAME_MODE_GPU 1 /* Frames are copied to an ID3D11Texture2D. */

typedef struct lumaidd_client_config {
    uint32_t struct_size;
    uint32_t frame_mode; /* LUMAIDD_FRAME_MODE_* */
    /* Expected size; 0 accepts the size the driver offers. */
    uint32_t width;
    uint32_t height;
    /* Adapter LUID to open the textures on; both 0 uses the driver's render adapter. */
    uint32_t adapter_luid_low;
    int32_t adapter_luid_high;
    /* GPU mode only, optional: an ID3D11Device* on the render adapter, not
     * used by the caller concurrently with lumaidd_client_poll. NULL makes
     * the client create its own device (lumaidd_client_get_d3d11_device). */
    void* d3d11_device;
} lumaidd_client_config;

LUMAIDD_API lumaidd_status lumaidd_client_create(const lumaidd_client_config* config, lumaidd_client** client);

/* Connects to the virtual display with the given device instance ID. Blocks
 * for at most about 8 seconds. Returns LUMAIDD_READY on success. */
LUMAIDD_API lumaidd_status lumaidd_client_connect(lumaidd_client* client, const wchar_t* instance_id,
                                                  lumaidd_error* error);

/* Never waits for a future frame: returns LUMAIDD_FRAME, LUMAIDD_IDLE, or
 * LUMAIDD_READY after an automatic reconnect. Call it at the rate frames
 * are needed (e.g. every 16 ms). */
LUMAIDD_API lumaidd_status lumaidd_client_poll(lumaidd_client* client, lumaidd_error* error);

typedef struct lumaidd_frame {
    uint32_t struct_size;
    uint32_t width;
    uint32_t height;
    uint32_t dxgi_format;   /* DXGI_FORMAT value; currently always 87 (B8G8R8A8_UNORM). */
    uint64_t generation;    /* Resource generation the frame belongs to. */
    /* CPU mode: the pixels and the row pitch in bytes (only width * 4 bytes of
     * a row are pixels). NULL/0 in GPU mode. */
    const uint8_t* pixels;
    size_t stride;
    /* GPU mode: a borrowed ID3D11Texture2D* on the client's device. NULL in CPU mode. */
    void* d3d11_texture;
} lumaidd_frame;

/* The most recent frame. Valid until the next poll, disconnect or destroy;
 * LUMAIDD_E_INVALID_STATE if there is none yet. */
LUMAIDD_API lumaidd_status lumaidd_client_get_frame(lumaidd_client* client, lumaidd_frame* frame);

/* The ID3D11Device* the client uses in GPU mode (borrowed), or NULL. */
LUMAIDD_API void* lumaidd_client_get_d3d11_device(lumaidd_client* client);

typedef struct lumaidd_client_info {
    uint32_t struct_size;
    uint32_t protocol_version;    /* Negotiated protocol version, 0 if not connected. */
    uint32_t driver_capabilities; /* Capability bits announced by the driver. */
    uint32_t reconnects;
} lumaidd_client_info;

LUMAIDD_API lumaidd_status lumaidd_client_get_info(lumaidd_client* client, lumaidd_client_info* info);

/* Aborts a blocking connect or poll from any thread. The client then returns
 * LUMAIDD_E_CANCELLED; destroy it afterwards. */
LUMAIDD_API void lumaidd_client_cancel(lumaidd_client* client);

/* Disconnects and frees the client. NULL is ignored. */
LUMAIDD_API void lumaidd_client_destroy(lumaidd_client* client);

/* ------------------------------------------------------------------------
 * Display helpers. They use the Windows display configuration of the
 * current session and need no elevation.
 * ------------------------------------------------------------------------ */

/* GDI device name (e.g. \\.\DISPLAY3) of the virtual display's active path.
 * LUMAIDD_E_NOT_FOUND if the display is not active. */
LUMAIDD_API lumaidd_status lumaidd_display_find(const wchar_t* instance_id, wchar_t* buffer, size_t capacity,
                                                size_t* length, lumaidd_error* error);

/* Makes sure the virtual display is active with width x height at 60 Hz,
 * applying the mode if needed, and waits up to 10 seconds for confirmation. */
LUMAIDD_API lumaidd_status lumaidd_display_apply_mode(const wchar_t* instance_id, uint32_t width, uint32_t height,
                                                      lumaidd_error* error);

/* Rotates the desktop on the virtual display in place (0, 90, 180 or 270
 * degrees clockwise). width/height: the display's unrotated mode. */
LUMAIDD_API lumaidd_status lumaidd_display_set_rotation(const wchar_t* instance_id, uint32_t width, uint32_t height,
                                                        uint32_t degrees, lumaidd_error* error);

#ifdef __cplusplus
}
#endif

#endif /* LUMAIDD_H */

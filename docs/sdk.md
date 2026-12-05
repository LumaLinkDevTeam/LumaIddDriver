# SDK

The SDK lets an application create LumaIddDriver virtual displays and receive
their frames without implementing the [Frame Pipe protocol](protocol.md)
itself.

## Contents

The SDK package (`LumaIddDriver-SDK-*` build artifact, or `cmake --install`)
contains:

| Path | Content |
|------|---------|
| `bin/lumaidd.dll` | The SDK as a DLL with a stable C interface |
| `lib/lumaidd.lib` | Import library for `lumaidd.dll` |
| `include/lumaidd/lumaidd.h` | C interface |
| `include/lumaidd/lumaidd.hpp` | Header-only C++ RAII wrapper over the C interface |
| `lib/lumaidd_client.lib`, `lib/lumaidd_protocol.lib` | The C++ library, for static linking |
| `include/lumaidd/client/*.hpp`, `include/lumaidd/protocol/*.h` | Headers of the C++ library |
| `bin/lumaidd-device.exe` | Command-line tool to create, find, rotate and remove displays |
| `bin/frame-capture.exe` | Sample frame consumer (source in `samples/frame-capture`) |

Which interface to use:

- **C, C#, Rust, Python, Go, ...:** `lumaidd.dll` through `lumaidd.h` (P/Invoke
  or FFI). Its ABI is stable: functions are only added, and structures carry
  `struct_size` so they can grow.
- **C++ with the DLL:** `lumaidd.hpp`, which only wraps `lumaidd.h`.
- **C++, statically linked:** the `lumaidd::client` library. It is built with
  the static C runtime (`/MT`, `/MTd` for Debug) and C++20, and has no ABI
  guarantee between versions. With CMake you can also add this repository as a
  subdirectory and link the `lumaidd_client` target; it then uses the C
  runtime of the host project. The `.lib` files in the SDK package are always
  `/MT`, `/MTd`, so a project linking them must use the static C runtime too.

## Typical architecture

Creating a display requires elevation; receiving frames does not. Products
usually split the work:

```
[service (LocalSystem)]  -- lumaidd_device_create/close -->  Windows / driver
        ^ your own IPC
[application (user)]     -- lumaidd_client_* (frames) ----->  driver
```

Both processes load `lumaidd.dll`; they share nothing through it. A tool that
runs elevated can also do both in one process.

## Receiving frames (C)

```c
#include "lumaidd/lumaidd.h"

lumaidd_client_config config = {sizeof(config)};
config.frame_mode = LUMAIDD_FRAME_MODE_CPU;      /* or LUMAIDD_FRAME_MODE_GPU */
lumaidd_client* client = NULL;
lumaidd_client_create(&config, &client);

lumaidd_error error = {sizeof(error)};
if (lumaidd_client_connect(client, L"SWD\\LumaIddDriver\\VirtualDisplay", &error) < 0) { /* ... */ }

for (;;) {
    lumaidd_status status = lumaidd_client_poll(client, &error);
    if (status < 0) break;                       /* see lumaidd_status_string(status) */
    if (status == LUMAIDD_FRAME) {
        lumaidd_frame frame = {sizeof(frame)};
        lumaidd_client_get_frame(client, &frame);
        /* frame.pixels / frame.stride (CPU) or frame.d3d11_texture (GPU) */
    } else {
        Sleep(2);                                /* LUMAIDD_IDLE or LUMAIDD_READY */
    }
}
lumaidd_client_destroy(client);
```

Rules:

- `lumaidd_client_poll` never waits for a frame. `LUMAIDD_IDLE` is normal: a
  static desktop produces no new frames, and the last frame stays available.
- After a disconnect, `poll` reconnects by itself (up to 3 times per connect)
  and returns `LUMAIDD_READY` for the new resource generation. After
  `LUMAIDD_E_RECONNECT_LIMIT`, call `lumaidd_client_connect` again.
- A frame returned by `lumaidd_client_get_frame` is valid until the next
  `poll`, a disconnect or `destroy`. Copy what you need.
- A client is used by one thread at a time. `lumaidd_client_cancel` may be
  called from any thread to abort a blocking `connect` or `poll`.
- Only one client can be connected to a display at a time; a second one gets
  an error until the first disconnects.
- Frames are `B8G8R8A8_UNORM` (DXGI format 87).

### CPU and GPU mode

- **CPU mode** copies every frame into system memory (`pixels`, `stride`).
  Simple, works from any language.
- **GPU mode** copies every frame into an `ID3D11Texture2D`
  (`d3d11_texture`) on a D3D11 device on the adapter the driver renders on.
  Pass your own device in `lumaidd_client_config.d3d11_device` to use the
  texture directly in your pipeline (for example a hardware encoder);
  otherwise the client creates one (`lumaidd_client_get_d3d11_device`). Do not
  use the device concurrently with `lumaidd_client_poll`.

## Creating displays (C)

```c
lumaidd_device_config config = {sizeof(config)};
config.instance_name = L"Studio";        /* NULL: "VirtualDisplay" */
config.width = 2560;
config.height = 1440;
config.monitor_name = "My Screen";       /* NULL: "LumaIdd" */
config.physical_width_mm = 597;          /* Optional, both or neither: Windows */
config.physical_height_mm = 336;         /* recommends scaling from the size. */
lumaidd_device* device = NULL;
lumaidd_error error = {sizeof(error)};
lumaidd_status status = lumaidd_device_create(&config, &device, &error);
/* LUMAIDD_E_ACCESS_DENIED if the process is not elevated. */

wchar_t id[256];
size_t length;
lumaidd_device_get_instance_id(device, id, 256, &length);   /* SWD\LumaIddDriver\Studio */
lumaidd_display_apply_mode(id, 2560, 1440, &error);         /* optional */
/* ... */
lumaidd_device_close(device);            /* removes the display */
```

With `LUMAIDD_DEVICE_PERSISTENT` the display stays after `lumaidd_device_close`
and process exit, until `lumaidd_device_remove`. See
[device-creation.md](device-creation.md) for the details, including how the
physical size affects scaling.

## Display helpers

| Function | Purpose |
|----------|---------|
| `lumaidd_display_find` | GDI name (`\\.\DISPLAYn`) of the display's active path |
| `lumaidd_display_apply_mode` | Make the display active with its mode; waits up to 10 s |
| `lumaidd_display_set_rotation` | Rotate the desktop on the display by 0, 90, 180 or 270 degrees |

They act on the Windows display configuration of the current session and need
no elevation.

## Building

The SDK is built with CMake; see [building.md](building.md).

# Creating a virtual display

LumaIddDriver does not create a display on its own. An application creates a
**software device**; Windows then loads the driver for it, and the driver
exposes one virtual monitor. Several devices (virtual displays) can exist at
the same time.

## Prerequisites

1. The driver package is installed, for example:

   ```
   pnputil /add-driver LumaIddDriver.inf /install
   ```

2. The process that creates the device runs **elevated** (administrator) or
   as a service. Receiving frames does not need elevation, so a common setup
   is a service that creates displays and a normal application that consumes
   them.

## The easy ways

- **Command line:** `lumaidd-device` (from the SDK package):

  ```
  lumaidd-device create --width 2560 --height 1440 --name Studio --monitor-name "My Screen"
  lumaidd-device find --name Studio
  lumaidd-device rotate --width 2560 --height 1440 --degrees 90 --name Studio
  ```

  Without `--persistent`, the display exists until you press Ctrl+C. With
  `--persistent` it stays until `lumaidd-device remove --name Studio`.
  `--physical-size 597x336` sets the physical size in millimeters (see
  [Scaling](#scaling)).

- **lumaidd.dll:** `lumaidd_device_create`, `lumaidd_device_close` and
  `lumaidd_device_remove`; see [sdk.md](sdk.md).

The rest of this page describes what these do, for applications that call
`SwDeviceCreate` themselves.

## Device identity

| Item | Value |
|------|-------|
| Parent | `HTREE\ROOT\0` |
| Enumerator name | `LumaIddDriver` |
| Instance ID (`pszInstanceId`) | An instance name chosen by the creator, default `VirtualDisplay` |
| Hardware ID | `LumaIddDriver\VirtualDisplay` |
| Resulting device instance ID | `SWD\LumaIddDriver\<instance name>` |

The instance name may contain letters, digits, `-` and `_`, at most 32
characters. Each name is a separate virtual display. Windows remembers the
arrangement, scaling and orientation of a display by its identity, so reusing
the same name brings back the same settings.

## Creation properties

All properties use the property set `{E762BF3E-8AC4-4512-A1FA-0724388D50F6}`
and `DEVPROP_STORE_SYSTEM`:

| Property | pid | Type | Required |
|----------|----:|------|----------|
| Width in pixels | 2 | `DEVPROP_TYPE_UINT32` | yes |
| Height in pixels | 3 | `DEVPROP_TYPE_UINT32` | yes |
| Monitor name | 4 | `DEVPROP_TYPE_STRING` | no |
| Physical width in millimeters | 5 | `DEVPROP_TYPE_UINT32` | no (with pid 6) |
| Physical height in millimeters | 6 | `DEVPROP_TYPE_UINT32` | no (with pid 5) |

- Each side must be between 1 and 16384 pixels.
- The monitor has exactly one mode: width × height at 60 Hz. Windows may still
  rotate the desktop on it.
- The monitor name is what Windows display settings show. It must be
  printable ASCII, at most 13 characters; the default is `LumaIdd`.
- The physical size is set with both properties or neither; each side must be
  between 1 and 4095 mm. See [Scaling](#scaling).
- A missing, malformed or unsupported value fails the device start; no mode is
  exposed and the reason is written to the Event Log.
- To change the resolution, remove the device and create it again.

The driver does not impose encoder-specific rules. If your application encodes
the frames (many encoders require even sizes, for example), validate the size
before creating the device.

## Monitor identity

The driver describes the monitor to Windows with a generated EDID (manufacturer
ID `LID`, product code 1, a serial number derived from the device instance ID,
and the monitor name). Modes that an EDID timing cannot describe (a side above
4095 pixels, or a pixel clock above 655.35 MHz) are described with a DisplayID
2.0 section followed by the EDID. That EDID carries the same mode at a lower
refresh rate, scaled down if a side exceeds 4095 pixels, for software that
reads only the EDID.

## Scaling

Windows recommends a scaling factor for each display from its resolution and
the physical size in the monitor description, the same way it does for a
physical monitor. Pass the physical size of the screen that finally shows the
frames (for example the client device of a streaming application), and
Windows recommends the scaling a monitor of that size would get. Examples
measured on Windows 11 with 3840 × 2160:

| Physical size | Recommended scaling |
|---------------|--------------------:|
| 344 × 194 mm (15.6") | 300% |
| 597 × 336 mm (27") | 150% |
| 1000 × 563 mm (45") | 300% |

Without a physical size, the driver reports the size of a 96 DPI panel. For
typical monitor resolutions this gives 100%. For high resolutions the panel
becomes large (3840 × 2160 at 96 DPI is 46"), and Windows treats displays
above about 32" (diagonal) like a TV viewed from a distance and recommends
more (300% in this case). Users can still change the scaling in the display
settings; Windows remembers it per monitor.

## Lifetime

The device exists while the `HSWDEVICE` handle returned by `SwDeviceCreate` is
open; closing the handle, or the process exiting, removes it. To keep a device
after the creating process exits, call
`SwDeviceSetLifetime(handle, SWDeviceLifetimeParentPresent)`. To remove such a
device later, call `SwDeviceCreate` again with the same instance name (this
returns a handle to the existing device), set the lifetime back to
`SWDeviceLifetimeHandle` and close the handle.

## Example

```cpp
#include <windows.h>
#include <swdevice.h>
#include <devpropdef.h>
#pragma comment(lib, "swdevice.lib")

constexpr GUID kPropertySet{0xe762bf3e, 0x8ac4, 0x4512, {0xa1, 0xfa, 0x07, 0x24, 0x38, 0x8d, 0x50, 0xf6}};
constexpr DEVPROPKEY kWidthKey{kPropertySet, 2};
constexpr DEVPROPKEY kHeightKey{kPropertySet, 3};
constexpr DEVPROPKEY kNameKey{kPropertySet, 4};

void CALLBACK OnCreated(HSWDEVICE, HRESULT result, void* context, PCWSTR)
{
    *static_cast<HRESULT*>(context) = result;  // Signal your own event here.
}

HRESULT CreateDisplay(UINT32 width, UINT32 height, HSWDEVICE* device, HRESULT* created)
{
    SW_DEVICE_CREATE_INFO info{};
    info.cbSize = sizeof(info);
    info.pszInstanceId = L"VirtualDisplay";
    info.pszzHardwareIds = L"LumaIddDriver\\VirtualDisplay\0";
    info.pszDeviceDescription = L"LumaIddDriver Virtual Display";
    info.CapabilityFlags = SWDeviceCapabilitiesRemovable |
                           SWDeviceCapabilitiesSilentInstall |
                           SWDeviceCapabilitiesDriverRequired;

    static wchar_t name[] = L"My Screen";
    DEVPROPERTY properties[3]{};
    properties[0] = {{kWidthKey, DEVPROP_STORE_SYSTEM, nullptr}, DEVPROP_TYPE_UINT32, sizeof(width), &width};
    properties[1] = {{kHeightKey, DEVPROP_STORE_SYSTEM, nullptr}, DEVPROP_TYPE_UINT32, sizeof(height), &height};
    properties[2] = {{kNameKey, DEVPROP_STORE_SYSTEM, nullptr}, DEVPROP_TYPE_STRING, sizeof(name), name};

    return SwDeviceCreate(L"LumaIddDriver", L"HTREE\\ROOT\\0", &info,
                          ARRAYSIZE(properties), properties, OnCreated, created, device);
}
```

## Making the display active

Windows usually extends the desktop to a new display automatically. To make
sure it is active with exactly its mode, or to rotate it, use
`lumaidd_display_apply_mode` and `lumaidd_display_set_rotation` (or
`lumaidd-device create --apply-mode` and `lumaidd-device rotate`). They find
the display that belongs to the device instance through the Windows display
configuration and need no elevation.

## Receiving frames

Once the monitor is active, any process in the active console session can
read its frames through the Frame Pipe; see [sdk.md](sdk.md) and
[protocol.md](protocol.md). A client that only needs the desktop image can also
capture the virtual monitor with Desktop Duplication or
Windows.Graphics.Capture like any other display.

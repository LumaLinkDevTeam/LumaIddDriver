# Creating a virtual display

LumaIddDriver does not create a display on its own. An application creates a
**software device** with `SwDeviceCreate`; Windows then loads the driver for
it, and the driver exposes one virtual monitor.

## Prerequisites

1. The driver package is installed, for example:

   ```
   pnputil /add-driver LumaIddDriver.inf /install
   ```

2. The process that creates the device runs **elevated** (administrator or
   LocalSystem). A service is a good owner for long-lived displays.

## Device identity

| Item | Value |
|------|-------|
| Parent | `HTREE\ROOT\0` |
| Enumerator name | `LumaIddDriver` |
| Instance ID | `VirtualDisplay` |
| Hardware ID | `LumaIddDriver\VirtualDisplay` |
| Resulting device instance ID | `SWD\LUMAIDDDRIVER\VIRTUALDISPLAY` |

The instance ID is fixed in this version, so only one virtual display can
exist at a time.

## Mode properties

The resolution is chosen when the device is created, through two device
properties. Both are **required** and of type `DEVPROP_TYPE_UINT32`:

| Property | fmtid | pid |
|----------|-------|----:|
| Width in pixels  | `{E762BF3E-8AC4-4512-A1FA-0724388D50F6}` | 2 |
| Height in pixels | `{E762BF3E-8AC4-4512-A1FA-0724388D50F6}` | 3 |

- Each side must be between 1 and 16384 pixels.
- The monitor has exactly one mode: width × height at 60 Hz. Windows may still
  rotate it.
- A missing, malformed or unsupported value fails the device start; no mode is
  exposed and the reason is written to the Event Log.
- To change the resolution, remove the device and create it again.

The driver does not impose encoder-specific rules. If your application encodes
the frames (many encoders require even sizes, for example), validate the size
before creating the device.

## Example

```cpp
#include <windows.h>
#include <swdevice.h>
#include <devpropdef.h>
#pragma comment(lib, "onecore.lib")

constexpr DEVPROPKEY kWidthKey{
    {0xe762bf3e, 0x8ac4, 0x4512, {0xa1, 0xfa, 0x07, 0x24, 0x38, 0x8d, 0x50, 0xf6}}, 2};
constexpr DEVPROPKEY kHeightKey{
    {0xe762bf3e, 0x8ac4, 0x4512, {0xa1, 0xfa, 0x07, 0x24, 0x38, 0x8d, 0x50, 0xf6}}, 3};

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

    DEVPROPERTY properties[2]{};
    properties[0] = {{kWidthKey, DEVPROP_STORE_SYSTEM, nullptr}, DEVPROP_TYPE_UINT32, sizeof(width), &width};
    properties[1] = {{kHeightKey, DEVPROP_STORE_SYSTEM, nullptr}, DEVPROP_TYPE_UINT32, sizeof(height), &height};

    return SwDeviceCreate(L"LumaIddDriver", L"HTREE\\ROOT\\0", &info,
                          ARRAYSIZE(properties), properties, OnCreated, created, device);
}
```

The device exists while the `HSWDEVICE` handle is open; `SwDeviceClose`
removes it. Use `SwDeviceSetLifetime` if the device must outlive the creating
process.

## Receiving frames

Once the monitor is active, any process in the active console session can
read its frames through the Frame Pipe; see [protocol.md](protocol.md). A
client that only needs the desktop image can also capture the virtual monitor
with Desktop Duplication or Windows.Graphics.Capture like any other display.

# LumaIddDriver

An open-source Windows Indirect Display Driver (IddCx) that creates a virtual
monitor and hands its frames to any application through a documented,
app-agnostic interface.

- **Virtual monitor.** A UMDF 2 / IddCx driver. An application creates a
  software device with the resolution it wants; Windows treats it as a real
  monitor that can be extended, duplicated or rotated.
- **GPU frame delivery.** Every desktop frame is copied on the GPU into
  shared D3D11 textures (NT handles, keyed mutex). A client opens them by name
  and is told over a named pipe which texture holds the newest frame. Pixels
  never cross the pipe.
- **Open protocol.** The Frame Pipe protocol is fully specified, versioned and
  language-neutral, so any application can consume frames. Clients that only
  need the desktop image can also capture the monitor with Desktop Duplication
  or Windows.Graphics.Capture.

> **Status:** early development (0.1.0). The driver currently supports one
> virtual monitor with one 60 Hz mode chosen at creation time.

## Requirements

- Windows 10 version 2004 (build 19041) or later, or Windows 11, x64.
- Installing the driver requires administrator rights.

## Getting started

1. **Install the driver package**

   ```
   pnputil /add-driver LumaIddDriver.inf /install
   ```

2. **Create a virtual display** from an elevated process with
   `SwDeviceCreate`, passing the width and height as device properties. See
   [docs/device-creation.md](docs/device-creation.md).

3. **Receive frames** by connecting to the device's Frame Pipe. See
   [docs/protocol.md](docs/protocol.md).

## Documentation

| Document | Content |
|----------|---------|
| [docs/device-creation.md](docs/device-creation.md) | Device identity, mode properties and an example |
| [docs/protocol.md](docs/protocol.md) | Frame Pipe protocol specification |
| [docs/building.md](docs/building.md) | Build requirements, build steps and test signing |
| [docs/roadmap.md](docs/roadmap.md) | Planned work |

## Repository layout

| Path | Content |
|------|---------|
| `driver/` | Driver source, INF and Visual Studio project |
| `protocol/` | Frame Pipe protocol definitions and codec, shared by the driver and clients |
| `docs/` | Documentation |
| `.github/workflows/` | CI build |

## Building

```
msbuild LumaIddDriver.sln -t:restore -p:RestorePackagesConfig=true
msbuild LumaIddDriver.sln -p:Configuration=Release -p:Platform=x64
```

See [docs/building.md](docs/building.md) for the required Visual Studio
components.

## Diagnostics

The driver writes its lifecycle events (device start, monitor arrival, swap
chain and Frame Pipe activity, errors) to the Windows **Application** event
log under the source `LumaIddDriver`.

## Code signing policy

Free code signing provided by [SignPath.io](https://about.signpath.io),
certificate by [SignPath Foundation](https://signpath.org).

Release binaries are built by GitHub Actions from this repository and signed
only after approval.

Team roles:

- Committers and reviewers: [Members](https://github.com/orgs/LumaLinkDevTeam/people)
- Approvers: [Tenko-Star](https://github.com/Tenko-Star)

## Privacy policy

This program will not transfer any information to other networked systems
unless specifically requested by the user or the person installing or
operating it.

The driver itself has no network functionality. It only shares frames with
local applications on the same computer, through the Frame Pipe described in
[docs/protocol.md](docs/protocol.md).

## License

LumaIddDriver is licensed under the [Microsoft Public License (MS-PL)](LICENSE).
It is derived from the
[Indirect Display Driver Sample](https://github.com/microsoft/Windows-driver-samples/tree/main/video/IndirectDisplay)
by Microsoft Corporation, which is published under the same license.

Copyright (c) 2026 LumaLinkDevTeam.

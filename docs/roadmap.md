# Roadmap

This list records planned work. Nothing here is implemented yet.

## Verification

- **Tests.** Unit tests for the protocol codec, the monitor description
  (EDID/DisplayID) builder and parser, the frame slot tracker and the client
  library.
- **Verification tool.** An end-to-end tool that creates a display, receives
  frames and checks timing and recovery, to be run on real Windows 10 and
  Windows 11 machines.

## Driver capabilities

- **Configurable refresh rate.** Today every mode is 60 Hz.
- **Multiple modes per monitor.** Today a monitor has exactly one mode, chosen
  at creation time.
- **HDR10, 10-bit and wide color gamut (WCG).** These need IddCx 1.10, which
  is available on Windows 11 version 23H2 and later. They will be optional
  features: the driver will check at runtime which IddCx capabilities the
  system provides (`IddCxGetVersion` and the IddCx function and field
  availability checks) and announce the result to clients through the
  capability bits of the Welcome message (see [protocol.md](protocol.md)).
  The monitor description (EDID/DisplayID) will advertise the matching color
  capabilities. On older systems, including Windows 10, the driver keeps
  working in SDR.

## SDK

- **More pixel formats.** The client library accepts B8G8R8A8_UNORM only;
  HDR formats will follow the driver capabilities above.

## Compatibility policy

- The minimum supported system is Windows 10 version 2004 (build 19041,
  IddCx 1.5), x64 only.
- New features are detected at runtime, never by comparing Windows build
  numbers.
- The Hello and Welcome messages never change their layout; protocol changes
  are introduced as new negotiated versions.
- `lumaidd.dll` keeps its C ABI stable: functions are only added, and
  structures only grow at the end.

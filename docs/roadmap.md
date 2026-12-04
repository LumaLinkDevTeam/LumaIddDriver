# Roadmap

This list records planned work. Nothing here is implemented yet.

## Integration

- **Client library and C ABI.** A reference client (`lumaidd.dll` +
  `lumaidd.h`) with a stable C ABI over the Frame Pipe protocol, so that C#,
  Rust and other languages can consume frames without implementing the
  protocol themselves. The DLL will be built and signed together with the
  driver.
- **Device creation tool.** A command-line tool and library that create and
  remove the virtual display (`SwDeviceCreate`).
- **Sample consumer.** A minimal application that connects to the Frame Pipe
  and displays or saves frames.
- **Tests.** Unit tests for the protocol codec and the frame slot tracker, and
  an end-to-end verification tool.

## Driver capabilities

- **Multiple instances.** Let the creator choose the instance ID so several
  virtual displays can exist at once, and remove the process-wide mode state
  the driver uses today.
- **Configurable refresh rate.** Today every mode is 60 Hz.
- **HDR10, 10-bit and wide color gamut (WCG).** These need IddCx 1.10, which
  is available on Windows 11 version 23H2 and later. They will be optional
  features: the driver will check at runtime which IddCx capabilities the
  system provides (`IddCxGetVersion` and the IddCx function and field
  availability checks) and announce the result to clients through the
  capability bits of the Welcome message (see [protocol.md](protocol.md)).
  On older systems, including Windows 10, the driver keeps working in SDR.

## Compatibility policy

- The minimum supported system is Windows 10 version 2004 (build 19041,
  IddCx 1.5), x64 only.
- New features are detected at runtime, never by comparing Windows build
  numbers.
- The Hello and Welcome messages never change their layout; protocol changes
  are introduced as new negotiated versions.

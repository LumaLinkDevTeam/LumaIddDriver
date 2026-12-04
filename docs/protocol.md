# Frame Pipe protocol

This document specifies how a client application receives the frames of a
LumaIddDriver virtual monitor. The protocol is language-neutral: every field is
serialized explicitly in big-endian byte order, and no native structure layout,
HANDLE value or COM pointer is ever transmitted.

The reference encoder and decoder are
[`protocol/include/lumaidd/protocol/pipe_protocol.h`](../protocol/include/lumaidd/protocol/pipe_protocol.h)
and [`protocol/src/pipe_protocol.cpp`](../protocol/src/pipe_protocol.cpp).

## Overview

- Each virtual display device has one named pipe, the **Frame Pipe**. The
  driver serves **one client at a time**; a second client gets
  `ERROR_PIPE_BUSY` until the first one disconnects.
- Pixels never travel over the pipe. The driver copies every desktop frame
  into one of **3 shared D3D11 textures** (NT handles, keyed mutex) and tells
  the client which one to read. The client opens the textures **by name**.
- A set of textures is a **generation**. A generation is created for one
  client session and invalidated when that session ends; the next client
  gets a new generation with new random names.

## Connecting

### Pipe name

```
\\.\pipe\LumaIddDriver.Frames.<encoded instance ID>
```

`<encoded instance ID>` is the device's full PnP instance ID (for example
`SWD\LUMAIDDDRIVER\VIRTUALDISPLAY`), upper-cased, with every `\` replaced by
`!` and every `.` replaced by `~`. The instance ID must be ASCII, contain
exactly two `\` separators (no empty parts), use only `A-Z 0-9 & - _ . { }`
after upper-casing, and be at most 199 bytes.

Example: `\\.\pipe\LumaIddDriver.Frames.SWD!LUMAIDDDRIVER!VIRTUALDISPLAY`

### Opening the pipe

- Open with `CreateFileW(..., GENERIC_READ | GENERIC_WRITE, ...)`, then switch
  to message mode with `SetNamedPipeHandleState(PIPE_READMODE_MESSAGE)`.
- Recommended: open with `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION` and
  verify that the pipe owner is `LocalService` or `LocalSystem` (the driver
  host runs as LocalService). This prevents another process from squatting the
  pipe name.
- Remote clients are rejected.

### Who may connect

- Any process in the **active console session**
  (`WTSGetActiveConsoleSessionId`), elevated or not. Interactive users may
  read and write the pipe but cannot create pipe instances.
- The session is checked again during the session; if the console session
  changes (for example a user switch), the driver ends the session.

## Message framing

One message per pipe message. Every message starts with a 12-byte header:

| Offset | Size | Field                                  |
|-------:|-----:|----------------------------------------|
| 0      | 4    | Magic `0x4C494444` (`'LIDD'`)          |
| 4      | 2    | Version                                |
| 6      | 2    | Type                                   |
| 8      | 4    | Payload size in bytes (excludes header) |

All integers are unsigned and big-endian unless noted. A message whose payload
size does not exactly match its type is invalid, and the driver closes the
session on any invalid message.

| Type | Name      | Direction        | Payload size |
|-----:|-----------|------------------|-------------:|
| 1    | Hello     | client → driver  | 10 + id length |
| 2    | Welcome   | driver → client  | 12 + id length |
| 3    | Resources | driver → client  | 28 + 3 × (4 + 78) = 274 |
| 4    | Ready     | client → driver  | 8  |
| 5    | Frame     | driver → client  | 36 |
| 6    | Complete  | client → driver  | 20 |

## Version negotiation

Hello and Welcome always carry header version **1**, and their layout will
never change, so any client can talk to any driver. Every later message
carries the **negotiated version** in its header.

The driver selects the highest version inside both the client's and its own
range. If the ranges do not overlap, the driver sends Welcome with selected
version 0 and closes the pipe.

This document describes protocol version **1**, the only version so far.

### Capabilities

Hello and Welcome carry a 32-bit capability mask. Version 1 defines no bits:
clients send 0 and must ignore any driver bit they do not recognize. Future
optional features (for example HDR frames) will be announced here.

## Messages

### Hello (client → driver)

| Size | Field |
|-----:|-------|
| 2    | Minimum version the client implements (≥ 1) |
| 2    | Maximum version the client implements (≥ minimum) |
| 4    | Client capabilities (0) |
| 2    | Instance ID length *n* |
| *n*  | Instance ID, canonical form (upper-case ASCII, no terminator) |

The instance ID must be the exact ID of the device this pipe belongs to.

### Welcome (driver → client)

| Size | Field |
|-----:|-------|
| 2    | Selected version (0 = no common version) |
| 2    | Driver minimum version |
| 2    | Driver maximum version |
| 4    | Driver capabilities |
| 2    | Instance ID length *n* |
| *n*  | Instance ID |

### Resources (driver → client)

Sent once the driver has a frame source (a desktop is being rendered to the
monitor). Until then the driver keeps the pipe open and waits.

| Size | Field |
|-----:|-------|
| 8    | Generation (non-zero) |
| 4    | Width in pixels |
| 4    | Height in pixels |
| 4    | `DXGI_FORMAT` of the textures |
| 4    | Render adapter LUID, `LowPart` |
| 4    | Render adapter LUID, `HighPart` (two's complement) |
| 3 × 82 | For each slot 0, 1, 2: u32 slot index, then the 78-byte ASCII texture name (no terminator) |

Texture names have the form
`Global\LumaIddDriver.Frame.<16 hex generation>.<32 hex random>.<slot digit>`.

The client must:

1. Create a D3D11 device on the adapter whose LUID matches. The textures are
   not usable from another adapter.
2. Open every slot with `ID3D11Device1::OpenSharedResourceByName(name,
   DXGI_SHARED_RESOURCE_READ, ...)` and query `IDXGIKeyedMutex` on each.
3. Reply with Ready.

### Ready (client → driver)

| Size | Field |
|-----:|-------|
| 8    | The generation from Resources |

### Frame (driver → client)

| Size | Field |
|-----:|-------|
| 8    | Generation |
| 8    | Frame number (starts at 1 for each generation) |
| 4    | Slot index (0..2) |
| 8    | Acquire key |
| 8    | Release key |

The client then:

1. Calls `AcquireSync(acquireKey, timeout)` on that slot's keyed mutex.
2. Reads the texture (for example `CopyResource` into its own texture).
3. Calls `ReleaseSync(releaseKey)`.
4. Sends Complete.

### Complete (client → driver)

| Size | Field |
|-----:|-------|
| 8    | Generation |
| 8    | Frame number |
| 4    | Slot index |

All three fields must match the last Frame exactly.

## Session flow

```
client                         driver
  |  Hello  ------------------->  |
  |  <-------------------  Welcome |
  |  <-----------------  Resources |   (once a desktop is rendered)
  |  Ready  ------------------->  |
  |  <---------------------  Frame |
  |  Complete ----------------->  |
  |  <---------------------  Frame |
  |  ...                          |
```

- Exactly one Frame is outstanding at a time: the driver sends the next Frame
  only after the matching Complete.
- The driver sends only the most recent frame. Frames rendered while the
  client still holds one are dropped, never queued.
- A static desktop produces no new frames. After a reconnect the driver
  republishes the last frame so the new client gets an image immediately.

### Timeouts

| Step | Limit |
|------|------:|
| Each handshake message (Hello, Ready) | 5 s |
| Complete after a Frame | 10 s |

On a timeout or any protocol violation the driver closes the session.

### Ending a session

Closing the pipe ends the session. The driver invalidates the generation and
creates a new one for the next client. A client must release every texture
and keyed mutex it opened; old textures stay alive only as long as some client
still holds them.

## Device lifetime

When the virtual display is disabled, removed or its mode changes, the driver
closes the pipe and recreates it for the next swap chain. Clients should
reconnect with a short back-off.

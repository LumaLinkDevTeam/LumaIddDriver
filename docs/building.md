# Building

## Requirements

- Windows 10 or 11, x64.
- Visual Studio 2026 with:
  - the **Desktop development with C++** workload,
  - **MSVC v145 Spectre-mitigated libraries (x64/x86)**,
  - the **Windows Driver Kit** component (provides the
    `WindowsUserModeDriver10.0` platform toolset).

The WDK headers, libraries and tools themselves come from NuGet, pinned in
[`driver/packages.config`](../driver/packages.config) (WDK and Windows SDK
10.0.28000.2526). A separately installed WDK is not needed. This WDK's build
tasks require MSBuild 18 (Visual Studio 2026); Visual Studio 2022 cannot load
them.

## Build

From an **x64 Native Tools Command Prompt for VS 2026** at the repository
root. MSBuild must be the 64-bit one (`MSBuild\Current\Bin\amd64\MSBuild.exe`):
the WDK NuGet package has no x86 tools, so a 32-bit MSBuild fails with
`TRK0005: Failed to locate: "stampinf.exe"`.

```
msbuild LumaIddDriver.sln -t:restore -p:RestorePackagesConfig=true
msbuild LumaIddDriver.sln -p:Configuration=Release -p:Platform=x64
```

The restore downloads the WDK and SDK packages into `packages\`.
`Directory.Build.props` imports them automatically.

Output:

| Path | Content |
|------|---------|
| `build\x64\<Configuration>\LumaIddDriver\` | Driver package: `LumaIddDriver.dll`, `LumaIddDriver.inf`, `lumaidddriver.cat` |
| `build\x64\<Configuration>\` | Driver DLL, PDB and import library |
| `build\obj\` | Intermediate files |

Both `build\` and `packages\` are ignored by Git.

## SDK, tools and samples

`lumaidd.dll`, the C++ client library, `lumaidd-device` and `frame-capture`
are built with CMake (3.21 or later, included with Visual Studio). They need
only the Windows SDK, not the WDK:

```
cmake -S . -B build\sdk -A x64
cmake --build build\sdk --config Release
cmake --install build\sdk --config Release --prefix build\package\sdk
```

The executables and `lumaidd.dll` are placed together in
`build\sdk\bin\<Configuration>\`. The install step produces the SDK package
layout described in [sdk.md](sdk.md). Everything is built with the static C
runtime, so no Visual C++ redistributable is needed.

CMake options (`-D<option>=ON|OFF`). Each defaults to `ON` when this
repository is built on its own and to `OFF` when it is added to another project
with `add_subdirectory`:

| Option | Effect |
|--------|--------|
| `LUMAIDD_STATIC_CRT` | Build with the static C runtime (`/MT`, `/MTd`). When `OFF`, the host project's runtime setting applies. |
| `LUMAIDD_BUILD_DLL` | Build `lumaidd.dll`. `lumaidd_client` and `lumaidd_protocol` are always built. |
| `LUMAIDD_BUILD_TOOLS` | Build `lumaidd-device` and `frame-capture`. Requires `LUMAIDD_BUILD_DLL`. |
| `LUMAIDD_INSTALL` | Generate the `install()` rules of the SDK libraries and headers. |
| `LUMAIDD_BUILD_TESTS` | Build the unit tests in `tests\` (run them with `ctest --test-dir build\sdk -C Release`). |

As a subdirectory, the output directories (`bin\`, `lib\`) are also left to the
host project.

## Versioning

The version is set in these places, which must match:

- `driver/LumaIddDriver.rc` (`FILEVERSION`, `PRODUCTVERSION` and the strings),
- `driver/LumaIddDriver.vcxproj` (`<Inf><TimeStamp>`), which StampInf writes
  into `DriverVer` of the packaged INF together with the build date,
- `CMakeLists.txt` (`project(... VERSION ...)`), `sdk/dll/lumaidd.rc` and the
  `LUMAIDD_VERSION_*` macros in `sdk/include/lumaidd/lumaidd.h`.

## Signing

The project does not sign (`SignMode=Off`): the package contains an unsigned
DLL and catalog. Release builds are produced by GitHub Actions
([`.github/workflows/build.yml`](../.github/workflows/build.yml)) and are
intended to be code-signed through the SignPath Foundation.

For local testing on a machine with test signing enabled
(`bcdedit /set testsigning on`), sign the DLL and the catalog with a test
certificate:

```
signtool sign /fd SHA256 /a /f test.pfx /p <password> build\x64\Release\LumaIddDriver\LumaIddDriver.dll
inf2cat /driver:build\x64\Release\LumaIddDriver /os:10_VB_X64,10_CO_X64
signtool sign /fd SHA256 /a /f test.pfx /p <password> build\x64\Release\LumaIddDriver\lumaidddriver.cat
pnputil /add-driver build\x64\Release\LumaIddDriver\LumaIddDriver.inf /install
```

The test certificate must be trusted in the local machine's **Trusted Root
Certification Authorities** and **Trusted Publishers** stores.

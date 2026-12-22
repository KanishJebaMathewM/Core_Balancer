# Building on Windows

The validated toolchain is MSYS2 UCRT64 G++ 13.2 on 64-bit Windows 10 with Windows PowerShell 5.1. The source targets C++17 and uses the Windows PDH, PSAPI, User32, and Advapi32 import libraries. The executable uses the C++ runtime DLLs from the same toolchain. Other toolchains or Windows releases require separate validation.

## Check the toolchain

Expose the UCRT64 toolchain's bin directory on PATH in your PowerShell session. Check which compiler the shell will use and confirm that its target is `x86_64-w64-mingw32`. The target string alone does not identify the MSYS2 runtime variant.

```powershell
$compiler = (Get-Command g++.exe -CommandType Application -ErrorAction Stop).Source
& $compiler --version
& $compiler -dumpmachine
& $compiler -print-file-name=libpdh.a
& $compiler -print-file-name=libpsapi.a
```

If a library check prints only the bare filename, verify that the selected compiler belongs to a complete UCRT64 toolchain. If the executable reports missing runtime DLLs, check that it is launched with the same toolchain bin directory on PATH.

## Compile

Run the [README build block](../README.md#build) from the repository root. It defines the toolchain flags and common source list, builds the monitor, and places the executable under `build/`.

To build the test executable, continue in the same PowerShell session after the README build block.

```powershell
& $compiler @flags tests\test_main.cpp tests\pressure_tests.cpp tests\decision_tests.cpp tests\reliability_tests.cpp @commonSources -o build\corebalancer_tests.exe -lpdh -lpsapi -luser32 -ladvapi32
if ($LASTEXITCODE -ne 0) { throw "CoreBalancer test build failed (exit $LASTEXITCODE)." }
.\build\corebalancer_tests.exe
```

The production and test recipes use the source list, compiler flags, and Windows libraries from the validated build. The project uses a direct compiler invocation and an in-repository test harness. See [testing](testing.md) for runtime checks.

## Build the owned-worker test target

Use the same `$compiler` and `$flags` initialized in the README. These sources are exclusive to the test target.

```powershell
& $compiler @flags tests\lease\test_main.cpp tests\lease\lease_model_tests.cpp tests\lease\priority_lease.cpp tests\lease\owned_worker.cpp -o build\corebalancer_lease_tests.exe -luser32 -ladvapi32
if ($LASTEXITCODE -ne 0) { throw "Owned-worker test build failed (exit $LASTEXITCODE)." }
.\build\corebalancer_lease_tests.exe --synthetic
```

See [owned-worker tests](owned-worker-test.md) for the explicit live commands and containment guarantees.

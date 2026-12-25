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

## CMake and CTest build

The CMake target graph is the authoritative source for production, deterministic test,
Windows integration, owned-worker, independent recovery watchdog and experiment harness targets.

```powershell
$cmake = (Get-Command cmake.exe -CommandType Application -ErrorAction Stop).Source
& $cmake -S . -B build\cmake-release -G "MinGW Makefiles" `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_CXX_COMPILER=(Get-Command g++.exe -CommandType Application).Source
& $cmake --build build\cmake-release --parallel
& (Get-Command ctest.exe -CommandType Application).Source `
  --test-dir build\cmake-release --output-on-failure
```

For a Debug build:

```powershell
& $cmake -S . -B build\cmake-debug -G "MinGW Makefiles" `
  -DCMAKE_BUILD_TYPE=Debug `
  -DCMAKE_CXX_COMPILER=(Get-Command g++.exe -CommandType Application).Source
& $cmake --build build\cmake-debug --parallel
& (Get-Command ctest.exe -CommandType Application).Source `
  --test-dir build\cmake-debug --output-on-failure
```

To turn compiler warnings into build errors:

```powershell
-DCOREBALANCER_WARNINGS_AS_ERRORS=ON
```

Coverage and sanitizer builds are optional:

```powershell
-DCOREBALANCER_ENABLE_COVERAGE=ON
-DCOREBALANCER_ENABLE_SANITIZERS=ON
```

Coverage and sanitizer options are for GCC/MinGW validation. They do not establish
MSVC compatibility, and they do not cover Win32 kernel or power-loss behavior.

The normal CMake build includes the monitor, test executables and the test-only
benchmark target. To build just the experiment and its independent watchdog:

```powershell
cmake --build build\cmake-release --target corebalancer_phase4r3_experiment corebalancer_test_recovery_watchdog corebalancer
```

Run CTest after building. The `corebalancer_phase4r3_experiment` target is
test-only and does not add priority-write imports to the production monitor.
See [testing](testing.md) for regression, recovery, and controlled experiment commands.

## Build the owned-worker test target

The owned-worker executable is included in the CMake build; these sources are exclusive to that test target.

```powershell
cmake --build build\cmake-release --target corebalancer_lease_tests
.\build\corebalancer_lease_tests.exe --synthetic
```

See [owned-worker tests](owned-worker-test.md) for the explicit live commands and containment guarantees.

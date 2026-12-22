# Rebuild the M7 EOSR DLL for Windows x64

The December 2, 2026 M7 binary package contains `EOSSDK-Win64-Shipping.dll` (1,121,280 bytes). Its SHA-256 is `d277548734827bebe7f827fe2e9642e1f2dd5183c8bab924a947edd1bd14d729`.

This ZIP contains the working files for that build, including the uncommitted lobby code and tests. The base Git commit was `46e4b4fcc4ea9aab8f91e3a27333fffb5f904f97` on `ror2-local-lobby-current-main`. The DLL identifies itself as `eosr 0.1.0-alpha (46e4b4f-dirty)`. `M7-SOURCE-MANIFEST.json` records the SHA-256 of each project file, the paths changed from the base commit, the included untracked files, and the project inputs recorded by MSBuild. The source archive includes the EOS headers, vendored Monocypher, CMake configuration and test sources.

## Build

Use Windows x64 with Visual Studio 2026 Build Tools, the Desktop development with C++ workload, MSVC v145 toolset 14.51.36231 (compiler 19.51.36248.0), Windows SDK 10.0.26100.0, and CMake 4.3.1-msvc1. The December build used the CMake supplied with Visual Studio. Python 3 runs the verifier.

Extract the ZIP. Open Developer PowerShell for VS 2026 in the directory containing this file and `CMakeLists.txt`. Run these commands with a fresh build directory. The revision argument preserves the original embedded build ID outside a Git checkout.

```powershell
cmake -S . -B build-m7 -G "Visual Studio 18 2026" -A "x64,version=10.0.26100.0" -T "v145,version=14.51.36231" "-DEOSR_VERSION=0.1.0-alpha" "-DEOSR_BUILD_REVISION=46e4b4f-dirty"
cmake --build build-m7 --config Release --target eos_shared --parallel 1
python .\verify_m7.py .\build-m7\Release\EOSSDK-Win64-Shipping.dll
```

If CMake is missing from PATH, use the executable under `Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin` in your Visual Studio installation.

## Reproduce the published bytes

MSVC writes the current link time into two PE timestamp fields. It also embeds a source-location-dependent eight-digit identifier in the RTTI name for the internal `stub_owner` class. The verifier restores the three reference values in memory and checks the SHA-256 of the entire image. Any other byte difference fails verification. It prints the raw hash as well as the verified reference hash.

To create a separate DLL with the exact bytes of the published package, run the following command. The verifier writes the file only after the full-image hash matches. It preserves the raw build output.

```powershell
python .\verify_m7.py .\build-m7\Release\EOSSDK-Win64-Shipping.dll --write-exact .\EOSSDK-Win64-Shipping.dll
Get-FileHash -Algorithm SHA256 .\EOSSDK-Win64-Shipping.dll
```

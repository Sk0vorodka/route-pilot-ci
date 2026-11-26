$ErrorActionPreference = 'Stop'
$tools = 'C:/route-pilot-tools'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

function Check-Exit([string]$step) {
    if ($LASTEXITCODE -ne 0) { throw "$step failed with exit code $LASTEXITCODE" }
}

$ndkZip = "$tools/android-ndk-r28-windows.zip"
if (!(Test-Path "$tools/android-ndk-r28/build/cmake/android.toolchain.cmake")) {
    if (!(Test-Path $ndkZip)) {
        Write-Host 'Downloading Android NDK r28'
        & curl.exe -fSL --retry 3 --retry-delay 5 --connect-timeout 30 --max-time 900 `
            'https://dl.google.com/android/repository/android-ndk-r28-windows.zip' -o $ndkZip
        Check-Exit 'NDK download'
    }
    Expand-Archive $ndkZip "$tools" -Force
}

$env:PATH = "$tools/llvm-21.1.8/bin;$tools/geode-cli-4.0.2;$tools/cmake-3.31.6-windows-x86_64/bin;$tools/ninja;$env:PATH"
$env:CPM_SOURCE_CACHE = "$tools/cpm"
$env:GEODE_SDK = "$tools/geode-sdk-6.0.0"
$env:GEODE_BINDINGS_REPO_PATH = "$tools/bindings-78d5bb4"
# The host codegen build links against the Windows SDK, so the VS dev shell
# environment (LIB/INCLUDE) is required even though the compiler is clang-cl.
$vswhere = "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe"
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
& (Join-Path $vs 'Common7/Tools/Launch-VsDevShell.ps1') -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
$env:PATH = "$tools/llvm-21.1.8/bin;$tools/geode-cli-4.0.2;$tools/cmake-3.31.6-windows-x86_64/bin;$tools/ninja;$env:PATH"

# Build Codegen for the HOST with the pinned clang-cl (no MSVC exists here),
# then present the fresh binary as the cached generator: the age check uses
# it instead of trying to compile a host generator during the cross-build.
& cmake -S "$tools/bindings-78d5bb4/codegen" -B "$tools/codegen-host-build" -G Ninja `
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
Check-Exit 'Host Codegen configure'
& cmake --build "$tools/codegen-host-build" --config Release --parallel 4
Check-Exit 'Host Codegen compilation'
New-Item -ItemType Directory -Force "$repo/build-android/bindings/codegen" | Out-Null
Copy-Item "$tools/codegen-host-build/Codegen.exe" "$repo/build-android/bindings/codegen/Codegen.exe" -Force
(Get-Item "$repo/build-android/bindings/codegen/Codegen.exe").LastWriteTime = Get-Date

$androidZip = "$tools/geode-6.0.0-android64.zip"
if (!(Test-Path "$env:GEODE_SDK/bin/6.0.0/Geode.android64.so")) {
    if (!(Test-Path $androidZip)) {
        & curl.exe -fSL --retry 3 --connect-timeout 30 --max-time 300 `
            'https://github.com/geode-sdk/geode/releases/download/v6.0.0/geode-v6.0.0-android64.zip' -o $androidZip
        Check-Exit 'Geode android64 zip download'
    }
    Expand-Archive $androidZip "$tools/geode-android64-6.0.0" -Force
    $so = Get-ChildItem "$tools/geode-android64-6.0.0" -Recurse -Filter '*.so' | Select-Object -First 1
    if (!$so) { throw 'The android64 release did not contain a .so loader' }
    New-Item -ItemType Directory -Force "$env:GEODE_SDK/bin/6.0.0" | Out-Null
    Copy-Item $so.FullName "$env:GEODE_SDK/bin/6.0.0/Geode.android64.so" -Force
}

& cmake -S $repo -B "$repo/build-android" -G Ninja `
    -DCMAKE_TOOLCHAIN_FILE="$tools/android-ndk-r28/build/cmake/android.toolchain.cmake" `
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-23 `
    -DCMAKE_BUILD_TYPE=Release `
    -DGEODE_DISABLE_PRECOMPILED_HEADERS=ON -DBUILD_TESTING=ON
Check-Exit 'Android configure'
& cmake --build "$repo/build-android" --config Release --parallel 4
Check-Exit 'Android arm64 compilation'

& geode package new "$repo" --binary "$repo/build-android/artem.route_pilot.so" --output "$repo/build-android/artem.route_pilot.geode"
Check-Exit 'Android package'

New-Item -ItemType Directory -Force "$repo/artifacts/android" | Out-Null
Copy-Item "$repo/build-android/artem.route_pilot.geode" "$repo/artifacts/android/" -Force
& python -I "$repo/scripts/verify-package.py" "$repo/artifacts/android/artem.route_pilot.geode"
Check-Exit 'Android package verification'
$hash = (Get-FileHash "$repo/artifacts/android/artem.route_pilot.geode" -Algorithm SHA256).Hash.ToLowerInvariant()
[IO.File]::WriteAllText("$repo/artifacts/android/SHA256SUMS.txt", "$hash  artem.route_pilot.geode`n")
Write-Host 'Route Pilot Android package is ready.'

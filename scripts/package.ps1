param(
    [ValidateSet("arm64-v8a")]
    [string]$Abi = "arm64-v8a",
    [string]$BuildRoot = "build",
    [string]$AndroidPlatform = "android-28",
    [string]$NdkHome = "",
    [string]$Generator = "Ninja"
)

$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

if ([string]::IsNullOrWhiteSpace($NdkHome)) {
    if (-not [string]::IsNullOrWhiteSpace($env:ANDROID_HOME)) {
        $NdkHome = Join-Path $env:ANDROID_HOME "ndk/28.2.13676358"
    } elseif (-not [string]::IsNullOrWhiteSpace($env:ANDROID_NDK_HOME)) {
        $NdkHome = $env:ANDROID_NDK_HOME
    }
}
if (-not (Test-Path $NdkHome)) {
    throw "Android NDK 28.2.13676358 not found. Set ANDROID_HOME or ANDROID_NDK_HOME."
}

$toolchain = Join-Path $NdkHome "build/cmake/android.toolchain.cmake"
$buildDir = Join-Path $repoRoot "$BuildRoot-$Abi"

cmake -S $repoRoot -B $buildDir -G $Generator `
    -DCMAKE_TOOLCHAIN_FILE="$toolchain" `
    -DANDROID_ABI="$Abi" `
    -DANDROID_PLATFORM="$AndroidPlatform" `
    -DANDROID_STL="c++_shared"

cmake --build $buildDir --target levi_package

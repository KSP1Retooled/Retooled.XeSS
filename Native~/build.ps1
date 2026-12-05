# Builds Retooled.XeSS.Native.dll and the test harness. Needs CMake, Ninja, LLVM's clang-cl, the Windows SDK and the
# Vulkan headers, from the Vulkan SDK or from a Vulkan-Headers checkout passed as -VulkanInclude.
#
#   build.ps1            builds the plugin and copies it into Plugins/x86_64
#   build.ps1 -Test      also runs the harness on Direct3D 12, which needs a GPU that XeSS supports
#
# A Unity editor that has loaded the plugin keeps the DLL open, so close it before building.
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',
    [switch]$Test,
    [string]$VulkanInclude
)

$ErrorActionPreference = 'Stop'
$native = $PSScriptRoot
$build = Join-Path $native "build/$Configuration"
$plugins = Join-Path $native '../Plugins/x86_64'

if (-not (Test-Path (Join-Path $native 'xess/inc/xess/xess.h'))) {
    throw "The XeSS SDK headers are missing from $native/xess/inc. Run fetch-sdk.ps1 first."
}

# CMake also needs LLVM's resource compiler and manifest tool, so the whole folder goes on PATH.
if (-not (Get-Command clang-cl -ErrorAction SilentlyContinue)) {
    $llvm = 'C:\Program Files\LLVM\bin'
    if (-not (Test-Path (Join-Path $llvm 'clang-cl.exe'))) { throw "clang-cl was not found on PATH or in $llvm" }
    $env:PATH = "$llvm;$env:PATH"
}

$vulkan = if ($VulkanInclude) { "-DVulkan_INCLUDE_DIR=$VulkanInclude" }
cmake -S $native -B $build -G Ninja `
    "-DCMAKE_BUILD_TYPE=$Configuration" `
    -DCMAKE_CXX_COMPILER=clang-cl `
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON `
    $vulkan
if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed' }

cmake --build $build
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }

if ($Test) {
    # The harness loads libxess.dll from the folder that holds the harness.
    $run = Join-Path $build 'harness'
    New-Item -ItemType Directory -Force $run | Out-Null
    Copy-Item (Join-Path $build 'XessHarness.exe') $run -Force
    Copy-Item (Join-Path $plugins 'libxess.dll') $run -Force
    foreach ($case in 'normal', 'early', 'removed', 'removed-build') {
        & (Join-Path $run 'XessHarness.exe') $case
        if ($LASTEXITCODE -ne 0) { throw "The harness failed the $case case" }
    }
}

Copy-Item (Join-Path $build 'Retooled.XeSS.Native.dll') $plugins -Force
Write-Host "Copied Retooled.XeSS.Native.dll to $(Resolve-Path $plugins)"

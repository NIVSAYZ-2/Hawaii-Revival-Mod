# Build the HR Patch dinput8.dll (32-bit dinput8 proxy) with the Camera Toolkit overlay.
# Usage: powershell -ExecutionPolicy Bypass -File src\build.ps1
#
# Toolchain: 32-bit MinGW-w64 (i686-w64-mingw32-gcc/g++). Either put it on PATH
# or point HR_TOOLS_DIR at its installation root.
#
# The DLL mixes C (patch/verify) and C++ (ImGui overlay) translation units, so it
# is compiled in two steps and linked with g++.
$ErrorActionPreference = 'Stop'

$patchDir = $PSScriptRoot
$out      = Join-Path $patchDir 'dinput8.dll'
$def      = Join-Path $patchDir 'dinput8.def'
$imgui    = Join-Path $patchDir 'third_party\imgui'
$objDir   = Join-Path $env:TEMP 'hr_camera_build'
$log      = Join-Path $objDir 'build.log'

function Find-Tool([string]$name) {
    # 1) PATH first
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return Get-Item $cmd.Source }
    # 2) optional search root for a local MinGW-w64 install
    if ($env:HR_TOOLS_DIR -and (Test-Path -LiteralPath $env:HR_TOOLS_DIR)) {
        $found = Get-ChildItem -Path $env:HR_TOOLS_DIR -Recurse -Filter $name -ErrorAction SilentlyContinue |
                 Select-Object -First 1
        if ($found) { return $found }
    }
    return $null
}

$gcc = Find-Tool 'i686-w64-mingw32-gcc.exe'
$gxx = Find-Tool 'i686-w64-mingw32-g++.exe'
if (-not $gcc) { throw "i686-w64-mingw32-gcc.exe not found (MinGW-w64 32-bit toolchain)" }
if (-not $gxx) { throw "i686-w64-mingw32-g++.exe not found (MinGW-w64 32-bit toolchain)" }
$bin = Split-Path -Parent $gcc.FullName

if (Test-Path -LiteralPath $objDir) { Remove-Item -LiteralPath $objDir -Recurse -Force }
New-Item -ItemType Directory -Path $objDir | Out-Null
New-Item -ItemType File -Path $log | Out-Null

function Invoke-Compile($exe, [string[]]$argList) {
    # PowerShell 5.1 turns native stderr into a terminating error under
    # $ErrorActionPreference='Stop' (the toolchain prints warnings there), so
    # run with 'Continue' and decide on $LASTEXITCODE instead.
    $oldPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & $exe @argList 2>&1 | Out-File -FilePath $log -Encoding utf8
    } finally {
        $ErrorActionPreference = $oldPreference
    }
    if ($LASTEXITCODE -ne 0) {
        Get-Content -LiteralPath $log -Tail 100 | Write-Host
        throw ("compile failed: " + $exe)
    }
}

# 1) C sources
$cflags = @('-O2', '-Wall', '-Wextra')
Invoke-Compile $gcc.FullName ($cflags + @('-c', (Join-Path $patchDir 'hr_patch_dll.c'),
                                 '-o', (Join-Path $objDir 'hr_patch_dll.o')))
Invoke-Compile $gcc.FullName ($cflags + @('-c', (Join-Path $patchDir 'hr_patch_verify.c'),
                                 '-o', (Join-Path $objDir 'hr_patch_verify.o')))

# 2) C++ sources (overlay + ImGui)
$cxxflags = @('-O2', '-Wall', '-Wextra', '-std=c++17',
              '-DIMGUI_IMPL_WIN32_DISABLE_GAMEPAD',
              '-DHR_CAMERA_DEBUG',
              '-I', $imgui,
              '-I', (Join-Path $imgui 'backends'))
$cxxSources = @(
    (Join-Path $patchDir 'hr_overlay.cpp'),
    (Join-Path $patchDir 'hr_camera.cpp'),
    (Join-Path $imgui 'imgui.cpp'),
    (Join-Path $imgui 'imgui_draw.cpp'),
    (Join-Path $imgui 'imgui_tables.cpp'),
    (Join-Path $imgui 'imgui_widgets.cpp'),
    (Join-Path $imgui 'backends\imgui_impl_win32.cpp'),
    (Join-Path $imgui 'backends\imgui_impl_dx11.cpp')
)
foreach ($src in $cxxSources) {
    $base = [System.IO.Path]::GetFileNameWithoutExtension($src)
    Invoke-Compile $gxx.FullName ($cxxflags + @('-c', $src, '-o', (Join-Path $objDir ($base + '.o'))))
}

# 3) Link
$objects = Get-ChildItem -LiteralPath $objDir -Filter '*.o' |
           ForEach-Object { $_.FullName }
$linkArgs = @('-shared', '-o', $out) + $objects + @(
    $def,
    '-lgdiplus', '-lgdi32', '-lshell32', '-lole32', '-luser32',
    '-ld3d11', '-ldxgi', '-ld3dcompiler', '-ldwmapi', '-limm32',
    '-static', '-static-libgcc', '-static-libstdc++',
    '-Wl,--kill-at',
    '-Wl,--no-insert-timestamp'
)
$oldPreference = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
try {
    & $gxx.FullName @linkArgs 2>&1 | Out-File -FilePath $log -Encoding utf8
} finally {
    $ErrorActionPreference = $oldPreference
}
if ($LASTEXITCODE -ne 0) {
    Get-Content -LiteralPath $log -Tail 120 | Write-Host
    throw "link failed"
}

# 4) Inspect the product
$objdump = Join-Path $bin 'objdump.exe'
if (-not (Test-Path -LiteralPath $objdump)) {
    $objdump = Join-Path $bin 'i686-w64-mingw32-objdump.exe'
}
if (Test-Path -LiteralPath $objdump) {
    $hdr = & $objdump -f $out 2>&1 | Out-String
    $exp = (& $objdump -p $out 2>&1 | Select-String -Pattern '^\s+\[\s*\d+\]') |
           ForEach-Object { $_.Line.Trim() }
    Write-Host "=== product ==="
    Write-Host $hdr.Trim()
    Write-Host "=== exports ==="
    $exp | Write-Host
}
Get-Item -LiteralPath $out | Select-Object Length, LastWriteTime, FullName | Format-List

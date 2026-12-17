# MinGW-w64 build for the LET IT DIE offline overlay mod (dinput8.dll).
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\build_mingw.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\build_mingw.ps1 -MinGW "C:\mingw64\bin"
param([string]$MinGW = $env:MINGW_BIN)

$ErrorActionPreference = "Stop"
if ($MinGW) {
    if (-not (Test-Path (Join-Path $MinGW "g++.exe"))) { throw "g++.exe not found under -MinGW: $MinGW" }
    $env:PATH = "$MinGW;$env:PATH"
}
if (-not (Get-Command g++ -ErrorAction SilentlyContinue)) {
    # Try a standard WinLibs installation from WinGet without embedding any user-specific path.
    $pkgs = Join-Path $env:LOCALAPPDATA "Microsoft\WinGet\Packages"
    if (Test-Path $pkgs) {
        $dir = Get-ChildItem $pkgs -Directory -Filter "BrechtSanders.WinLibs*" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($dir) {
            $cand = Join-Path $dir.FullName "mingw64\bin"
            if (Test-Path (Join-Path $cand "g++.exe")) { $env:PATH = "$cand;$env:PATH" }
        }
    }
}
if (-not (Get-Command g++ -ErrorAction SilentlyContinue)) {
    throw "MinGW-w64 g++ was not found. Install it and add its bin folder to PATH, or pass -MinGW <bin folder>."
}
Set-Location $PSScriptRoot
$out = "build"
New-Item -ItemType Directory -Force $out, "$out\obj" | Out-Null
$inc = @("-I","src","-I","third_party/imgui","-I","third_party/imgui/backends","-I","third_party/minhook/include")
$cxx = @(
  "src/dllmain.cpp","src/overlay_rpc.cpp","src/ue3.cpp","src/settings.cpp","src/items.cpp","src/savequeue.cpp","src/seh_ops.cpp",
  "third_party/imgui/imgui.cpp","third_party/imgui/imgui_draw.cpp","third_party/imgui/imgui_tables.cpp","third_party/imgui/imgui_widgets.cpp",
  "third_party/imgui/backends/imgui_impl_dx9.cpp","third_party/imgui/backends/imgui_impl_win32.cpp"
)
$c = @(
  "third_party/minhook/src/buffer.c","third_party/minhook/src/hook.c","third_party/minhook/src/trampoline.c","third_party/minhook/src/hde/hde64.c"
)
$objs = @()
foreach ($f in $cxx) {
  $o = Join-Path $out ("obj\" + ($f -replace '[\\/]','_') + ".o")
  & g++ -c -O2 -DNDEBUG -DUNICODE -D_UNICODE -std=c++17 @inc $f -o $o
  if ($LASTEXITCODE) { throw "compile failed: $f" }
  $objs += $o
}
foreach ($f in $c) {
  $o = Join-Path $out ("obj\" + ($f -replace '[\\/]','_') + ".o")
  & gcc -c -O2 -DNDEBUG @inc $f -o $o
  if ($LASTEXITCODE) { throw "compile failed: $f" }
  $objs += $o
}
& g++ -shared -o "$out\dinput8.dll" $objs "src/exports.def" -static-libgcc -static-libstdc++ "-Wl,--no-undefined" -ld3d9 -ldxguid -lwindowscodecs -lole32 -luser32 -lgdi32 -ldwmapi -lshlwapi -lversion -limm32
if ($LASTEXITCODE) { throw "link failed" }
Get-Item "$out\dinput8.dll" | Select-Object FullName, Length, LastWriteTime

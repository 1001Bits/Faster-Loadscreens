# Build Faster Loadscreens and stage the package.
$ErrorActionPreference = "Stop"
if (-not $env:VCPKG_ROOT) { $env:VCPKG_ROOT = "C:\vcpkg" }
$root = $PSScriptRoot

cmake -B "$root\build" -S "$root" -G "Visual Studio 17 2022" -A x64
cmake --build "$root\build" --config Release
if ($LASTEXITCODE -ne 0) { throw "build failed" }

Copy-Item "$root\build\Release\FasterLoadscreens.dll" `
          "$root\package\SKSE\Plugins\FasterLoadscreens.dll" -Force
Write-Host ">>> Staged package\SKSE\Plugins\FasterLoadscreens.dll" -ForegroundColor Green

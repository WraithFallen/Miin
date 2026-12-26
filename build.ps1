# Builds build\Release\Miin.dll with its .pdb. Needs VS 2022 (or Build Tools), CMake 3.21+, git, and vcpkg with VCPKG_ROOT set.
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
if (-not $env:VCPKG_ROOT) { throw "Set VCPKG_ROOT to your vcpkg folder first" }
$commit = "b93280e832f263dbef44e44cbe2936622a02f91a"
$lib = "extern\CommonLibSSE-NG"
if (-not (Test-Path "$lib\CMakeLists.txt")) {
    git clone https://github.com/CharmedBaryon/CommonLibSSE-NG $lib
    if ($LASTEXITCODE -ne 0) { throw "could not fetch CommonLibSSE-NG" }
    git -C $lib checkout --quiet $commit
    if ($LASTEXITCODE -ne 0) { throw "CommonLibSSE-NG has no commit $commit" }
}
$have = if (Test-Path "$lib\.git") { git -C $lib rev-parse HEAD } else { "unknown" }
if ($have -ne $commit) { throw "$lib is at $have, not at $commit. Delete the folder and run this again, or check that commit out yourself." }
$cm = Get-Command cmake -ErrorAction SilentlyContinue
if (-not $cm -or -not ((cmake --version | Select-Object -First 1) -match '(\d+\.\d+)') -or [version]$Matches[1] -lt [version]'3.21') {
    $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -products * -version '[17.0,18.0)' -latest -requires Microsoft.VisualStudio.Component.VC.CMake.Project -property installationPath
    if (-not $vs) { throw "CMake 3.21 or newer was not found: install it, or add it to Visual Studio 2022" }
    $env:PATH = "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;$env:PATH"
}
cmake --preset default
if ($LASTEXITCODE -ne 0) { throw "configure failed ($LASTEXITCODE)" }
cmake --build build --config Release --target Miin
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
Get-ChildItem build\Release\Miin.* | Select-Object Name, Length, LastWriteTime

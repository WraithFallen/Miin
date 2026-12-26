# Build + run the Miin Core offline unit tests (NO game needed).
# Proves the lock-free MPSC ring + the handler-safe formatter on the dev box.
# Usage:  pwsh -File build_core_test.ps1   (exit 0 = all pass)
$ErrorActionPreference = 'Stop'
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -products * -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio with the C++ workload was not found' }
$vc = "$vs\VC\Auxiliary\Build\vcvars64.bat"
cmd /c "call `"$vc`" >nul 2>&1 && cd /d `"$PSScriptRoot`" && cl /nologo /std:c++20 /EHsc /O2 /W4 /I include test\test_core.cpp /Fe:test_core.exe && .\test_core.exe"
exit $LASTEXITCODE

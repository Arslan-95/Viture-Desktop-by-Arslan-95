# Builds Viture-Desktop-By-Arslan-95.exe next to this script. -Out sets another name, e.g. while the program is running.
param([string]$Out = 'Viture-Desktop-By-Arslan-95.exe')
$ErrorActionPreference = 'Stop'
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -products * -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'C++ Build Tools not found' }
$obj = Join-Path $env:TEMP 'viture-screen-obj'
New-Item -ItemType Directory -Force $obj | Out-Null
$libs = 'user32.lib d3d11.lib dxgi.lib dxguid.lib d3dcompiler.lib setupapi.lib avrt.lib d2d1.lib dwrite.lib dwmapi.lib shell32.lib gdi32.lib magnification.lib'
$rc = "rc /nologo /fo `"$obj\app.res`" app.rc"
$cl = "cl /nologo /std:c++20 /O2 /W4 /EHsc /MT /utf-8 /DUNICODE /D_UNICODE main.cpp ui.cpp `"$obj\app.res`" /Fo`"$obj\\`" /Fe:$Out /link /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup $libs"
Push-Location $PSScriptRoot
try {
    cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && $rc && $cl"
    if ($LASTEXITCODE) { throw "Build failed ($LASTEXITCODE)" }
} finally { Pop-Location }

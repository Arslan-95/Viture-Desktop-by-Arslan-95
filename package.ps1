# Makes the files for GitHub Releases in dist\: the ZIP, and the installer if Inno Setup 6 is installed.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$name = 'Viture-Desktop-By-Arslan-95'
$out = "dist\$name"
& .\build.ps1 -Out "$name.exe"
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force "$out\sdk\x86_64" | Out-Null
Copy-Item "$name.exe", LICENSE, NOTICE, README.md $out
# Only what the app needs to run, with VITURE's notices. libusb is LGPL, so its source goes along.
Copy-Item sdk\LICENSE, sdk\NOTICE "$out\sdk"
Copy-Item sdk\x86_64\*.dll "$out\sdk\x86_64"
Copy-Item sdk\third_party\libusb-*-source.zip "$out\sdk"
# The SDK needs the Microsoft C++ runtime, which a clean Windows does not have.
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -products * -latest -property installationPath
$crt = Get-ChildItem "$vs\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -Directory | Sort-Object FullName | Select-Object -Last 1
if (-not $crt) { throw 'Microsoft C++ runtime not found' }
foreach ($f in 'msvcp140', 'vcruntime140', 'vcruntime140_1', 'concrt140') { Copy-Item "$($crt.FullName)\$f.dll" "$out\sdk\x86_64" }
Compress-Archive -Path $out -DestinationPath "dist\$name.zip" -Force
$iscc = "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe" | Where-Object { Test-Path $_ } | Select-Object -First 1
if ($iscc) {
    & $iscc /Q installer.iss
    if ($LASTEXITCODE) { throw 'Installer failed' }
} else { Write-Host 'Inno Setup 6 is not installed: no installer this time' }
Get-ChildItem dist -File | ForEach-Object { '{0}  {1:N1} MB' -f $_.Name, ($_.Length / 1MB) }

[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
$Source = Split-Path -Parent $PSCommandPath

$VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$VsInstall = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $VsInstall) {
	throw "Visual Studio C++ build tools were not found"
}
Import-Module (Join-Path $VsInstall "Common7\Tools\Microsoft.VisualStudio.DevShell.dll")
Enter-VsDevShell -VsInstallPath $VsInstall -SkipAutomaticLocation -DevCmdArguments "-arch=x64 -host_arch=x64" | Out-Null

$BuildDir = Join-Path $Source "build"
New-Item -ItemType Directory -Path $BuildDir -Force | Out-Null
Push-Location $BuildDir
try {
	& cl.exe /nologo /std:c++17 /EHsc /O2 /W4 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN `
		"$Source\test_timing_core.cpp" /link "/OUT:$BuildDir\test_timing_core.exe"
	if ($LASTEXITCODE -ne 0) {
		throw "MSVC core tests build failed with exit code $LASTEXITCODE"
	}
	& "$BuildDir\test_timing_core.exe"
	if ($LASTEXITCODE -ne 0) {
		throw "Core tests failed with exit code $LASTEXITCODE"
	}
} finally {
	Pop-Location
}

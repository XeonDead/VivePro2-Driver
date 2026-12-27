[CmdletBinding()]
param(
	[string]$LiquidVRInclude = "D:\LiquidVR\inc"
)

$ErrorActionPreference = "Stop"
$Source = Split-Path -Parent $PSCommandPath
if (-not (Test-Path (Join-Path $LiquidVRInclude "LiquidVR.h"))) {
	throw "LiquidVR.h not found under $LiquidVRInclude (pass -LiquidVRInclude <dir>)"
}

$VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$VsInstall = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $VsInstall) {
	throw "Visual Studio C++ build tools were not found"
}
Import-Module (Join-Path $VsInstall "Common7\Tools\Microsoft.VisualStudio.DevShell.dll")
Enter-VsDevShell -VsInstallPath $VsInstall -SkipAutomaticLocation -DevCmdArguments "-arch=x64 -host_arch=x64" | Out-Null

$BuildDir = Join-Path $Source "build"
$OutputDir = Join-Path $Source "bin"
New-Item -ItemType Directory -Path $BuildDir,$OutputDir -Force | Out-Null
$OutputExe = Join-Path $OutputDir "lvr-me-probe.exe"
$SourceFile = Join-Path $Source "probe.cpp"
Push-Location $BuildDir
try {
	& cl.exe /nologo /std:c++17 /EHsc /O2 /MD /W4 /permissive- /DNOMINMAX /I"$LiquidVRInclude" $SourceFile /link "/OUT:$OutputExe" d3d11.lib dxgi.lib d3dcompiler.lib winmm.lib
	if ($LASTEXITCODE -ne 0) {
		throw "MSVC build failed with exit code $LASTEXITCODE"
	}
	Write-Host "lvr-me-probe built at $OutputExe"
} finally {
	Pop-Location
}

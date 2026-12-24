[CmdletBinding()]
param(
	[string]$LiquidVRInclude = "D:\LiquidVR\inc",
	[string]$OpenVRInclude = "D:\openvr\headers",
	[string]$DistBinDir = ""
)

$ErrorActionPreference = "Stop"
$Source = Split-Path -Parent $PSCommandPath
if (-not (Test-Path (Join-Path $LiquidVRInclude "LiquidVR.h"))) {
	throw "LiquidVR.h not found under $LiquidVRInclude (pass -LiquidVRInclude <dir>)"
}
if (-not (Test-Path (Join-Path $OpenVRInclude "openvr_driver.h"))) {
	throw "openvr_driver.h not found under $OpenVRInclude (pass -OpenVRInclude <dir>)"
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
$OutputDll = Join-Path $OutputDir "lvr009.dll"
$SourceFile = Join-Path $Source "lvr009.cpp"
Push-Location $BuildDir
try {
	& cl.exe /nologo /std:c++17 /EHsc /O2 /MT /W4 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN `
		/I"$LiquidVRInclude" /I"$OpenVRInclude" `
		"$SourceFile" /LD /link "/OUT:$OutputDll" d3d11.lib dxgi.lib d3dcompiler.lib winmm.lib
	if ($LASTEXITCODE -ne 0) {
		throw "MSVC lvr009 build failed with exit code $LASTEXITCODE"
	}
	if (-not $DistBinDir) {
		$Workspace = Split-Path -Parent (Split-Path -Parent $Source)
		$DistBinDir = Join-Path $Workspace "dist\bin\win64"
	}
	if (Test-Path (Split-Path -Parent $DistBinDir)) {
		New-Item -ItemType Directory -Path $DistBinDir -Force | Out-Null
		Copy-Item -LiteralPath $OutputDll -Destination (Join-Path $DistBinDir "lvr009.dll") -Force
	}
	Write-Host "lvr009.dll built at $OutputDll"
} finally {
	Pop-Location
}

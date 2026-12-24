[CmdletBinding()]
param(
	[string]$DistBinDir = ""
)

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
$OutputDir = Join-Path $Source "bin"
New-Item -ItemType Directory -Path $BuildDir,$OutputDir -Force | Out-Null
$OutputExe = Join-Path $OutputDir "vp2-prio-helper.exe"
$SourceFile = Join-Path $Source "prio_helper.cpp"
Push-Location $BuildDir
try {
	& cl.exe /nologo /std:c++17 /EHsc /O2 /MT /W4 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_UNICODE /DUNICODE `
		"$SourceFile" /link "/SUBSYSTEM:CONSOLE" "/OUT:$OutputExe" advapi32.lib
	if ($LASTEXITCODE -ne 0) {
		throw "MSVC prio-helper build failed with exit code $LASTEXITCODE"
	}
	if (-not $DistBinDir) {
		$Workspace = Split-Path -Parent (Split-Path -Parent $Source)
		$DistBinDir = Join-Path $Workspace "dist\bin\win64"
	}
	if (Test-Path (Split-Path -Parent $DistBinDir)) {
		New-Item -ItemType Directory -Path $DistBinDir -Force | Out-Null
		Copy-Item -LiteralPath $OutputExe -Destination (Join-Path $DistBinDir "vp2-prio-helper.exe") -Force
	}
	Write-Host "vp2-prio-helper.exe built at $OutputExe"
} finally {
	Pop-Location
}

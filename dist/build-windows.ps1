[CmdletBinding()]
param(
	[string]$LiquidVRInclude = "D:\LiquidVR\inc",
	[string]$OpenVRInclude = "D:\openvr\headers"
)

$ErrorActionPreference = "Stop"
$Source = Split-Path -Parent $PSCommandPath
$Workspace = Split-Path -Parent $Source

Push-Location $Workspace
try {
	& cargo build --release -p driver-vivevr
	if ($LASTEXITCODE -ne 0) {
		throw "Cargo build failed with exit code $LASTEXITCODE"
	}

	$BinDir = Join-Path $Source "bin\win64"
	New-Item -ItemType Directory -Path $BinDir -Force | Out-Null
	& (Join-Path $Workspace "native\lvr009\build.ps1") -DistBinDir $BinDir -LiquidVRInclude $LiquidVRInclude -OpenVRInclude $OpenVRInclude
	if ($LASTEXITCODE -ne 0) {
		throw "lvr009 native build failed with exit code $LASTEXITCODE"
	}
	& (Join-Path $Workspace "native\prio-helper\build.ps1") -DistBinDir $BinDir
	if ($LASTEXITCODE -ne 0) {
		throw "prio-helper native build failed with exit code $LASTEXITCODE"
	}
	Copy-Item -LiteralPath (Join-Path $Workspace "target\release\driver_vivevr.dll") -Destination (Join-Path $BinDir "driver_viveVR.dll") -Force
	Copy-Item -LiteralPath (Join-Path $Source "bin\linux64\lens-distort") -Destination $BinDir -Recurse -Force
	Write-Host "Windows driver packaged at $BinDir"
} finally {
	Pop-Location
}

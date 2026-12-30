# Prints the path of Visual Studio 2022's vcvars64.bat (the supported toolchain, docs/BUILDING.md), found through
# vswhere, so any edition (Build Tools, Community, Professional, Enterprise) works. Prints nothing when none is installed.
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path -LiteralPath $vswhere)) { return }
$install = & $vswhere -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -latest -property installationPath
if (-not $install) { return }
$vcvars = Join-Path $install "VC\Auxiliary\Build\vcvars64.bat"
if (Test-Path -LiteralPath $vcvars) { $vcvars }

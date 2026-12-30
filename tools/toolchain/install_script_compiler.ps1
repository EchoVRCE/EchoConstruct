<#
.SYNOPSIS
    Installs the one compiler EditorMk2 needs to build scripted maps: the MSVC v14.38 toolset
    from Microsoft's free Visual Studio 2022 Build Tools. The EditorMk2 installer runs this silently
    when "Script compiler (MSVC 14.38)" is ticked.

.DESCRIPTION
    Does nothing if MSVC 14.38 is already present in any Visual Studio instance. Otherwise it
    downloads Microsoft's Build Tools bootstrapper and adds the 14.38 component. If a VS 2022 Build
    Tools instance already exists it modifies that one; if not, it installs a new one. The download
    comes from Microsoft and is not redistributed. The Build Tools licence is the user's to accept,
    so the EditorMk2 installer shows Microsoft's Build Tools licence terms before it calls this.

    Needs administrator rights and a 1-2 GB download. Exit code 0 means the toolset is present
    afterwards (a pending reboot counts as success). Any other code means it is not.

.PARAMETER UseWinget
    Install through winget rather than the downloaded bootstrapper.
#>
param([switch]$UseWinget)

$ErrorActionPreference = 'Stop'
$Component = 'Microsoft.VisualStudio.Component.VC.14.38.17.8.x86.x64'
$Bootstrapper = 'https://aka.ms/vs/17/release/vs_buildtools.exe'
$VsWhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'

# The same test the editor makes: some instance has VC\Tools\MSVC\14.38.*\bin\Hostx64\x64\cl.exe.
function Test-ScriptCompiler {
    if (-not (Test-Path $VsWhere)) { return $false }
    foreach ($root in & $VsWhere -products * -property installationPath -utf8) {
        $msvc = Join-Path $root 'VC\Tools\MSVC'
        if (-not (Test-Path $msvc)) { continue }
        foreach ($dir in Get-ChildItem $msvc -Directory -Filter '14.38.*') {
            if (Test-Path (Join-Path $dir.FullName 'bin\Hostx64\x64\cl.exe')) { return $true }
        }
    }
    return $false
}

if (Test-ScriptCompiler) {
    Write-Output 'MSVC 14.38 is already installed. Nothing to do.'
    exit 0
}

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    Write-Output 'Installing the script compiler needs administrator rights. Run this again as administrator.'
    exit 1
}

$quietArgs = @('--quiet', '--wait', '--norestart', '--nocache')
$vsArgs = $quietArgs + @('--add', $Component)

$existing = $null
if (Test-Path $VsWhere) {
    # Windows PowerShell's ConvertFrom-Json takes one string and returns a JSON array as one object.
    $instances = (& $VsWhere -products Microsoft.VisualStudio.Product.BuildTools -version '[17.0,18.0)' `
        -format json -utf8 | Out-String) | ConvertFrom-Json
    $existing = @($instances) | Select-Object -First 1
}

# Start-Process joins an argument array without quoting, so a path with spaces is quoted here.
function Invoke-Bootstrapper($exe, $arguments) {
    $argLine = ($arguments | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
    return (Start-Process -FilePath $exe -ArgumentList $argLine -Wait -PassThru).ExitCode
}

if ($UseWinget -and -not $existing) {
    & winget install --id Microsoft.VisualStudio.2022.BuildTools --exact --silent `
        --accept-package-agreements --accept-source-agreements --override ($vsArgs -join ' ')
    $code = $LASTEXITCODE
} else {
    if ($UseWinget) {
        # winget only reports "already installed" here; it cannot add a component.
        Write-Output "Build Tools is already installed at $($existing.installationPath). winget cannot add a component to it, so Microsoft's Build Tools installer is used instead."
    }
    $exe = Join-Path $env:TEMP 'vs_buildtools.exe'
    try {
        Invoke-WebRequest -Uri $Bootstrapper -OutFile $exe -UseBasicParsing
    } catch {
        Write-Output "Could not download Microsoft's Build Tools installer from $Bootstrapper. Check the internet connection (and any proxy or firewall) and run this again. The error was: $($_.Exception.Message)"
        exit 1
    }

    if ($existing) {
        $path = $existing.installationPath
        # Build Tools before 17.8 has no 14.38 component to add, so it is updated first.
        if ([version]$existing.installationVersion -lt [version]'17.8') {
            Write-Output "Build Tools $($existing.installationVersion) at $path is older than 17.8. Updating it first."
            $code = Invoke-Bootstrapper $exe (@('update', '--installPath', $path) + $quietArgs)
            if ($code -ne 0 -and $code -ne 3010) {
                Write-Output "Updating Build Tools failed with code $code. Open Visual Studio Installer from the Start menu, click Update next to Visual Studio Build Tools 2022, wait for it to finish, then run this again."
                exit 1
            }
        }
        $vsArgs = @('modify', '--installPath', $path) + $vsArgs
    }
    $code = Invoke-Bootstrapper $exe $vsArgs
}

# 3010: installed, reboot pending. The compiler works before the reboot.
if (($code -eq 0 -or $code -eq 3010) -and (Test-ScriptCompiler)) {
    Write-Output 'MSVC 14.38 is installed. EditorMk2 will find it automatically.'
    exit 0
}
Write-Output "The Build Tools installer finished with code $code and MSVC 14.38 is still not present."
exit 1

# Static and stand-in-host checks of EchoMapLoader.dll, a nevr-runtime plugin (no game; scratch roots only):
#   1. PE (T1): the five nevr exports under both the Nevr* and the pre-rename Nvr* names, setup_bindings, no Shutdown,
#      no imports but KERNEL32.dll and what Rust's standard library names, VERSIONINFO major = kLoaderApiVersion. Must-fails: the same export
#      check given the list plus Shutdown fails, and so does the list without the Nvr* names.
#   2. A stand-in nevr host (maploader_host_test.exe --load, not echovr.exe) (T2): LoadLibrary writes nothing;
#      NevrPluginInitEx with a fake v8 context then writes the log (the witness that the log is live), sends
#      loader.attach host=nevr to the host log, indexes the maps and refuses to patch the foreign image.
#   3. ECHOMAPS_TESTMAP=1 on a root that does not exist yet (T4): the root and maps folder appear only at
#      init, and only maps\.testmap is read.
#   4. No ECHOMAPS_ROOT (T3): under <X>\plugins the root is <X>\echomaps, never inside nevr's content
#      folder; an old <X>\content\echomaps is reported to the host; under <X>\other it is refused through
#      the host log and nothing is created.
#   5. A stand-in with only a refused file: its notice is still flushed although nothing is hooked.
#   6. A pre-rename (6.16.x) stand-in on a scratch nevr layout: Nvr* exports, a context without the v8 tail.
# For EvrMapLoader.dll only the PE part, with the entry points of evr_host.h: maploader_host_test starts that DLL itself.
# Exit code 0 only when every check passes.

param([Parameter(Mandatory)][string]$Dll, [Parameter(Mandatory)][string]$HostTest, [string]$Exe = "", [string]$Scratch = "")

$ErrorActionPreference = "Stop"
$vcvars = "$(& (Join-Path $PSScriptRoot '..\..\tools\find_vcvars.ps1'))"
if (-not $vcvars) { throw "Visual Studio 2022 C++ tools not found through vswhere (docs/BUILDING.md)" }
if (-not $Scratch) { $Scratch = Join-Path (Split-Path -Parent $HostTest) "scratch\tmp" }
$Scratch = (New-Item -ItemType Directory -Force (Join-Path $Scratch ("plugin_check_" + $PID))).FullName
$failed = 0
function Check($ok, $what) {
    if ($ok) { Write-Host "ok    $what" } else { Write-Host "FAIL  $what"; $script:failed++ }
}

# No real paths: the plugin and the host test see only scratch folders.
$env:LOCALAPPDATA = Join-Path $Scratch "localappdata"
Remove-Item Env:\ECHOMAPS_ROOT, Env:\ECHOMAPS_TESTMAP -ErrorAction SilentlyContinue

$entryPoints = @("PluginGetInfo", "PluginGetApiVersion", "PluginGetCapabilities", "PluginInitEx", "PluginOnGameStateChange")
# nevr 6.16.x resolves only the Nvr* spellings; 6.17+ prefers Nevr* and falls back to Nvr*.
# setup_bindings: the game calls it for a map's script program, whose module is the loader itself.
$required = @($entryPoints | ForEach-Object { "Nevr$_"; "Nvr$_" }) + "setup_bindings"
$evr = (Split-Path -Leaf $Dll) -eq "EvrMapLoader.dll"
if ($evr) { $required = "EvrMapLoaderStart", "EvrMapLoaderVersion", "setup_bindings" }
function Export-Problems([string[]]$names) {
    $problems = @($required | Where-Object { $names -notcontains $_ } | ForEach-Object { "missing $_" })
    # Without Shutdown nevr never unloads the plugin, so the detours never point into freed code.
    foreach ($shutdown in "NevrPluginShutdown", "NvrPluginShutdown") {
        if ($names -contains $shutdown) { $problems += "exports $shutdown" }
    }
    $problems += @($names | Where-Object { $required -notcontains $_ } | ForEach-Object { "unexpected export $_" })
    return ,$problems
}

$exports = cmd /c "`"$vcvars`" -vcvars_ver=14.38 >nul 2>&1 && dumpbin /nologo /exports `"$Dll`""
$names = @($exports | ForEach-Object { if ($_ -match '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]{8}\s+(\S+)') { $Matches[1] } })
$problems = Export-Problems $names
$expected = if ($evr) { "$($required -join ', ')" } else { "the five nevr entry points in both spellings and setup_bindings, no Shutdown" }
Check ($problems.Count -eq 0) "exports exactly $expected (got: $($names -join ', '); $($problems -join '; '))"
$withShutdown = Export-Problems ($names + "NevrPluginShutdown")
Check ($withShutdown -contains "exports NevrPluginShutdown") "must-fail: the same check refuses an export list with NevrPluginShutdown added"
if (-not $evr) {
    $nevrOnly = Export-Problems @($names | Where-Object { $_ -notlike "Nvr*" })
    Check ($nevrOnly -contains "missing NvrPluginGetInfo") "must-fail: the same check refuses an export list without the Nvr* spellings"
}

$imports = cmd /c "`"$vcvars`" -vcvars_ver=14.38 >nul 2>&1 && dumpbin /nologo /imports `"$Dll`""
$dlls = @($imports | Where-Object { $_ -match '^\s{4}\S+\.dll\s*$' } | ForEach-Object { $_.Trim().ToUpper() })
# The script checker (loader/script-check) brings Rust's standard library, whose random numbers, waits, home folder and
# sockets name these five. We call none of them: no code of ours uses the network.
$rust = "API-MS-WIN-CORE-SYNCH-L1-2-0.DLL", "BCRYPTPRIMITIVES.DLL", "NTDLL.DLL", "USERENV.DLL", "WS2_32.DLL"
$others = @($dlls | Where-Object { $_ -ne "KERNEL32.DLL" -and $rust -notcontains $_ })
Check (($dlls -contains "KERNEL32.DLL") -and $others.Count -eq 0) "imports only KERNEL32.dll and Rust's five system DLLs (got: $($dlls -join ', '))"

$ver = (Get-Item $Dll).VersionInfo
if ($evr) {
    $lists = Get-Content -Raw (Join-Path $PSScriptRoot '..\..\CMakeLists.txt')
    if ($lists -notmatch 'set\(ECHO_RELEASE_VERSION "([\d.]+)"\)') { throw "ECHO_RELEASE_VERSION not found in CMakeLists.txt" }
    $release = $Matches[1]
    Check ($ver.FileVersion -eq $release -and $ver.ProductVersion -eq $release) "VERSIONINFO $release, the release's version (got $($ver.FileVersion), $($ver.ProductVersion))"
    Remove-Item -Recurse -Force $Scratch
    if ($failed) { Write-Host "FAILED: $failed check(s)"; exit 1 }
    Write-Host "PASSED"
    exit 0
}
$format = Get-Content -Raw (Join-Path $PSScriptRoot '..\..\src\distribution\include\echo\distribution\kfclvl_format.hpp')
if ($format -notmatch 'kLoaderApiVersion\s*=\s*(\d+)') { throw "kLoaderApiVersion not found in kfclvl_format.hpp" }
$api = [int]$Matches[1]
Check ($ver.FileMajorPart -eq $api -and $ver.FileVersion -like "$api.*" -and $ver.ProductVersion -like "$api.*") "VERSIONINFO $api in numbers and texts, as kLoaderApiVersion (got $($ver.FileMajorPart), $($ver.FileVersion), $($ver.ProductVersion))"

if ($Exe) {
    $md5 = (Get-FileHash -Algorithm MD5 $Exe).Hash.ToLower()
    Check ($md5 -eq "caa05ee3bca2f5df0809994e93e2cc05") "echovr.exe md5 is the pinned build ($md5)"
    & $HostTest --verify-exe $Exe | ForEach-Object { Write-Host "      $_" }
    Check ($LASTEXITCODE -eq 0) "the 6 hook prologues, the 6 D2c sites (3 hooks, 2 calls, the R load), both D2c globals, the 6 origin sites and the 14 engine-limit sites match the binary on disk"
}

function Run-Host([string]$dll, [string[]]$extra, [string]$mode = "--load") {
    $out = @(& $HostTest $mode $dll @extra 2>&1 | ForEach-Object { "$_" })
    $out | ForEach-Object { Write-Host "      > $_" }
    return [pscustomobject]@{ Exit = $LASTEXITCODE; Out = $out }
}
function Count($lines, $pattern) { return @($lines | Select-String -Pattern $pattern).Count }

# 2. The stand-in nevr host on the fixture maps.
$root = Join-Path $Scratch "standin"
& $HostTest --fixture $root
Check ($LASTEXITCODE -eq 0) "fixture maps written to $root"
$env:ECHOMAPS_ROOT = $root
$run = Run-Host $Dll @("-level", "alpha")
Remove-Item Env:\ECHOMAPS_ROOT
$log = @(Get-Content (Join-Path $root "EchoMapLoader.log") -ErrorAction SilentlyContinue)
$log | ForEach-Object { Write-Host "      | $_" }
Check ($run.Exit -eq 0) "the stand-in host loads the plugin and calls it (exit $($run.Exit))"
Check ((Count $run.Out '^load\.after_loadlibrary log=no ') -eq 1) "LoadLibrary writes nothing: DllMain does no work"
Check ((Count $run.Out '^load\.after_init rc=0 log=yes ') -eq 1) "InitEx returns 0 and writes the log (the witness that 'nothing at load' is live)"
Check ((Count $run.Out '^load\.info name=EchoMapLoader version=\d+\.\d+\.\d+ api=8 caps=0x2C$') -eq 1) "GetInfo, API 8, capabilities ALTERS_GAMEPLAY|ALTERS_RULES|HOOKS_ENGINE"
Check ((Count $run.Out "^host\| EchoMapLoader 1 loader\.attach EchoMapLoader api=$api host=nevr nevr_api=8 ctx_size=\d+ ") -eq 1) "the host log gets loader.attach ... host=nevr at info"
Check ((Count $run.Out '^host\| EchoMapLoader 2 loader\.guard\.refused ') -ge 1) "and the guard refusal on the foreign image at warning"
Check ((Count $log "^\S+ \S+ loader\.attach EchoMapLoader api=$api host=nevr ") -eq 1) "the loader's own log starts with loader.attach host=nevr"
Check ((Count $log 'loader\.map\.indexed') -eq 2) "both fixture maps indexed"
Check ((Count $log 'loader\.map\.identity map_id=local\.(alpha|beta) version=\S+ sha256=[0-9a-f]{64} level_hash=[0-9a-f]{16}$') -eq 2) "loader.map.identity per map: map_id, version, sha256, level_hash"
Check ((Count $log 'loader\.session pre-arm alpha\.kfclvl \(-level alpha\)') -eq 1) "-level alpha on the host command line pre-arms alpha"
Check ((Count $log 'loader\.install\.refused.*nothing was patched') -eq 1) "the prologue guard refuses a non-echovr image, and nothing is patched"
Check ((Count $log 'loader\.install \d+ hooks armed') -eq 0) "no hook armed on a foreign image"
Check ((Count $log 'loader\.guard\.refused index-lookup') -eq 1) "the D2c guards are verified too (IndexLookup refused on a foreign image)"
Check ((Count $log 'loader\.limits\.') -eq 0) "beta asks for raised engine limits, but a loader that hooked nothing never raises any"
Check ((Count $log 'loader\.nevr\.level name=mpl_arena_a symbol=1234567890abcdef state=1->2$') -eq 1) "OnGameStateChange logs the host's level"
Check ((Count $log '\(testmap\)|loader\.testmap') -eq 0) "a normal launch is not a test launch"

# 3. ECHOMAPS_TESTMAP=1 on a fresh root.
$fresh = Join-Path $Scratch "fresh\content\echomaps"
$env:ECHOMAPS_ROOT = $fresh
$env:ECHOMAPS_TESTMAP = "1"
$run = Run-Host $Dll @()
Remove-Item Env:\ECHOMAPS_ROOT, Env:\ECHOMAPS_TESTMAP
$log = @(Get-Content (Join-Path $fresh "EchoMapLoader.log") -ErrorAction SilentlyContinue)
Check ((Count $run.Out '^load\.after_loadlibrary log=no root=no$') -eq 1) "LoadLibrary creates no root folder"
Check ((Count $run.Out '^load\.after_init rc=0 log=yes root=yes maps=yes$') -eq 1) "InitEx creates <root> (two levels deep) and <root>\maps"
Check ((Count $log 'loader\.maps folder .*\\maps\\\.testmap \(testmap\)$') -eq 1) "ECHOMAPS_TESTMAP=1 reads only maps\.testmap"

# 4. No ECHOMAPS_ROOT: the root follows the plugin's own folder.
$nevr = Join-Path $Scratch "nevr\echovr"
$plugins = New-Item -ItemType Directory -Force (Join-Path $nevr "plugins")
Copy-Item $Dll $plugins
$run = Run-Host (Join-Path $plugins "EchoMapLoader.dll") @()
Check ((Count $run.Out ('^load\.after_init rc=0 log=yes root=yes maps=yes$')) -eq 1 -and
       (Test-Path (Join-Path $nevr "echomaps\EchoMapLoader.log"))) "<X>\plugins\EchoMapLoader.dll serves <X>\echomaps"
Check (-not (Test-Path (Join-Path $nevr "content"))) "and creates nothing in nevr's content folder"
Check ((Count $run.Out '^host\| EchoMapLoader 2 loader\.root\.old ') -eq 0) "and reports no old root where there is none"
$stale = Join-Path $Scratch "nevrstale\echovr"
New-Item -ItemType Directory -Force (Join-Path $stale "content\echomaps\maps") | Out-Null
$stalePlugins = New-Item -ItemType Directory -Force (Join-Path $stale "plugins")
Copy-Item $Dll $stalePlugins
$run = Run-Host (Join-Path $stalePlugins "EchoMapLoader.dll") @()
Check ((Count $run.Out '^host\| EchoMapLoader 2 loader\.root\.old .*content\\echomaps still exists: nevr reads it as a content pack') -eq 1) "an old <X>\content\echomaps is reported to the host as a warning"
$other = New-Item -ItemType Directory -Force (Join-Path $Scratch "elsewhere\other")
Copy-Item $Dll $other
$run = Run-Host (Join-Path $other "EchoMapLoader.dll") @()
Check ($run.Exit -eq 0 -and (Count $run.Out '^host\| EchoMapLoader 2 loader\.root\.refused .*not under a nevr plugins folder') -eq 1) "must-fail: <X>\other\EchoMapLoader.dll has no root, and says so to the host"
Check (-not (Test-Path (Join-Path $Scratch "elsewhere\content"))) "and creates nothing"

# 5. Only a refused (format 1) file installed: nothing is hooked, yet its notice is still flushed, from
#    a thread of its own (-headless: to the log only, no box).
$root = Join-Path $Scratch "refused"
$maps = New-Item -ItemType Directory -Force (Join-Path $root "maps")
$stage = New-Item -ItemType Directory -Force (Join-Path $root "stage")
[IO.File]::WriteAllText((Join-Path $stage "manifest.json"), '{"format":1,"name":"old","level_hash":"a000000000000009"}')
Compress-Archive -Path (Join-Path $stage "manifest.json") -DestinationPath (Join-Path $root "old.zip")
Move-Item (Join-Path $root "old.zip") (Join-Path $maps "old.kfclvl")
$env:ECHOMAPS_ROOT = $root
$run = Run-Host $Dll @("-headless")
Remove-Item Env:\ECHOMAPS_ROOT
Check ($run.Exit -eq 0) "refused-only install: the stand-in host returns"
$log = @(Get-Content (Join-Path $root "EchoMapLoader.log") -ErrorAction SilentlyContinue)
$log | ForEach-Object { Write-Host "      | $_" }
Check ((Count $log 'loader\.map\.refused old\.kfclvl') -eq 1) "the format-1 file is refused"
Check ((Count $log 'loader\.install skipped') -eq 1) "nothing is hooked"
Check ((Count $log 'loader\.notice 1 lines \(headless: log only\)') -eq 1) "its notice is still flushed without any hook"

# 6. A pre-rename nevr host (6.16.x: Nvr* exports only, no v8 context tail) on a scratch nevr layout:
#    <X>\plugins\EchoMapLoader.dll serves the maps in <X>\echomaps\maps and pre-arms -level alpha.
$legacy = Join-Path $Scratch "nevr616\echovr"
$legacyRoot = New-Item -ItemType Directory -Force (Join-Path $legacy "echomaps")
& $HostTest --fixture $legacyRoot.FullName
Check ($LASTEXITCODE -eq 0) "fixture maps written to the scratch nevr layout"
$plugins = New-Item -ItemType Directory -Force (Join-Path $legacy "plugins")
Copy-Item $Dll $plugins
$run = Run-Host (Join-Path $plugins "EchoMapLoader.dll") @("-level", "alpha") "--load-pre-rename"
$log = @(Get-Content (Join-Path $legacy "echomaps\EchoMapLoader.log") -ErrorAction SilentlyContinue)
Check ($run.Exit -eq 0 -and (Count $run.Out '^load\.exports prefix=Nvr found=all$') -eq 1) "a 6.16.x host finds every entry point by its Nvr* name (exit $($run.Exit))"
Check ((Count $run.Out '^load\.after_init rc=0 log=yes root=yes maps=yes$') -eq 1) "and its InitEx starts the loader on <X>\echomaps"
Check ((Count $log 'loader\.map\.identity map_id=local\.alpha version=\S+ sha256=[0-9a-f]{64} level_hash=[0-9a-f]{16}$') -eq 1) "map alpha resolves by id from the nevr layout's maps folder"
Check ((Count $log 'loader\.session pre-arm alpha\.kfclvl \(-level alpha\)') -eq 1) "-level alpha pre-arms alpha.kfclvl"
Check ((Count $log 'loader\.nevr\.level') -eq 0) "a context without the v8 tail is never read past ctx_size"

Remove-Item -Recurse -Force $Scratch
if ($failed) { Write-Host "FAILED: $failed check(s)"; exit 1 }
Write-Host "PASSED"

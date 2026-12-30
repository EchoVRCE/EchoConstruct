# Is this PC in use? The one detector for every guard script: no GPU work, tests or heavy tools while somebody plays a
# game or works in the editor. Dot-source it, then call Get-PcBusy: $null when clear, else one reason, "<arm>: <detail>",
# naming the arm and the process or app id. Any arm trips it:
#   name        a process named echovr* (not EchoVR_Launcher, which sits in the tray while nobody plays), or one that a
#               pattern in pc_busy_names.txt beside this script matches, when that file is there;
#   steam       Steam's RunningAppID is non-zero (HKCU\Software\Valve\Steam), unless a development tool explains it;
#   steamapps   a process whose exe is under a \steamapps\common\ folder;
#   editor      the program that ECHO_EDITOR_EXE names, except PIDs -Except owns (an object with an Owns([int] pid) method);
#   fullscreen  SHQueryUserNotificationState reports a D3D full-screen app or QUNS_BUSY (any store's game);
#   gamelist    a process Windows' own game list names (HKCU\System\GameConfigStore\Children\*\MatchedExeFullPath):
#               by path, or by exe name when the process's path cannot be read. Not the Meta app's own window.
# Development tools (the s&box editor and others in $PcBusyDevTools) are not games: steamapps and gamelist skip
# them, and so does steam while one runs from \steamapps\common\ and nothing else does.
# -Ignore (an object with Owns([int] pid), such as a hidden-desktop job) hides its own processes from every arm:
# a game that a test started does not count.
# A read error is busy ("<arm>: unreadable (...)"); a key that is absent (Steam not installed) is clear. An empty
# string or $null for an arm's parameter turns that arm off; only selftests do that. One call costs a few tens of ms.
#   tools\pc_busy.ps1                       (run, not dot-sourced) prints "BUSY: <reason>" and exits 1, or prints
#                                              "clear" and exits 0; an error prints "BUSY: pc_busy error (...)"
#                                              and exits 2. -PcBusyInputs splats into Get-PcBusy (selftests).
#   tools\pc_busy.ps1 -SelfTest [-Scratch <dir>]
# checks the production pattern and readers and the run-as-script answer, then plants each arm with fakes production
# never matches and requires its trip within 2 s, then $null once it clears.
param([Alias('SelfTest')] [switch] $PcBusySelfTest, [Alias('Scratch')] [string] $PcBusyScratch,
      [hashtable] $PcBusyInputs = @{})

$PcBusyGamePattern = '^echovr(?!_Launcher$).*$'
$PcBusyNames = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'pc_busy_names.txt'
if (Test-Path -LiteralPath $PcBusyNames) { $PcBusyGamePattern += '|' + (@(Get-Content -LiteralPath $PcBusyNames) -join '|') }
$PcBusyEditorPath = $env:ECHO_EDITOR_EXE
# The Meta app's window. Windows lists it as a game, but it stays open while nobody plays. Exactly this path.
$PcBusyMetaApp = 'C:\Program Files\Oculus\Support\oculus-client\Client.exe'
# By path: all of the s&box folder but the game itself, and the usual editors.
$PcBusyDevTools = '\\sbox\\(?!sbox\.exe$)|\\(blender|Unity|Unity Hub|UnrealEditor|Godot[^\\]*)\.exe$'

if (-not ('EchoTools.PcBusyNative' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
namespace EchoTools {
  public static class PcBusyNative {
    [DllImport("shell32.dll")] public static extern int SHQueryUserNotificationState(out int state);
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(int access, bool inherit, int pid);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool QueryFullProcessImageNameW(IntPtr process, int flags, StringBuilder path, ref int size);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    const int ProcessQueryLimitedInformation = 0x1000;

    // Limited access reads elevated and protected processes' paths and never reads their memory.
    public static string[] ImagePaths(int[] pids) {
      var paths = new string[pids.Length];
      var path = new StringBuilder(32768);
      for (int i = 0; i < pids.Length; i++) {
        IntPtr process = OpenProcess(ProcessQueryLimitedInformation, false, pids[i]);
        if (process == IntPtr.Zero) continue;
        int size = path.Capacity;
        if (QueryFullProcessImageNameW(process, 0, path, ref size)) paths[i] = path.ToString(0, size);
        CloseHandle(process);
      }
      return paths;
    }
  }
}
'@
}

$QunsBusyStates = @{ 2 = 'QUNS_BUSY'; 3 = 'QUNS_RUNNING_D3D_FULL_SCREEN' }
$PcBusyGameListCache = @{}

function Get-NotificationState {
  $state = 0
  $hr = [EchoTools.PcBusyNative]::SHQueryUserNotificationState([ref] $state)
  if ($hr -ne 0) { throw ("SHQueryUserNotificationState HRESULT 0x{0:X8}" -f $hr) }
  $state
}

function Get-SteamRunningAppId([Microsoft.Win32.RegistryKey] $Hive = [Microsoft.Win32.Registry]::CurrentUser,
                               [string] $SubKey = 'Software\Valve\Steam') {
  $key = $Hive.OpenSubKey($SubKey)
  if (-not $key) { return [int64] 0 }
  try { [int64] $key.GetValue('RunningAppID', 0) } finally { $key.Close() }
}

# Cached per key; re-read when a game is added or removed, or after 60 s.
function Get-WindowsGameList([Microsoft.Win32.RegistryKey] $Hive = [Microsoft.Win32.Registry]::CurrentUser,
                             [string] $SubKey = 'System\GameConfigStore\Children') {
  $key = $Hive.OpenSubKey($SubKey)
  if (-not $key) { return }
  try {
    $cached = $PcBusyGameListCache[$key.Name]
    if ($cached -and $cached.SubKeys -eq $key.SubKeyCount -and ([datetime]::UtcNow - $cached.ReadAt).TotalSeconds -lt 60) { return $cached.Paths }
    $paths = @(foreach ($childName in $key.GetSubKeyNames()) {
      $child = $key.OpenSubKey($childName)
      if ($child) { try { $child.GetValue('MatchedExeFullPath') } finally { $child.Close() } }
    }) | Where-Object { $_ }
    $PcBusyGameListCache[$key.Name] = @{ SubKeys = $key.SubKeyCount; ReadAt = [datetime]::UtcNow; Paths = @($paths) }
    $paths
  } finally { $key.Close() }
}

function Get-PcBusy {
  param([string] $NamePattern = $PcBusyGamePattern,
        [string] $SteamappsMarker = '\steamapps\common\',
        [string] $EditorPath = $PcBusyEditorPath,
        [scriptblock] $SteamAppId = { Get-SteamRunningAppId },
        [scriptblock] $NotificationState = { Get-NotificationState },
        [scriptblock] $GameList = { Get-WindowsGameList },
        [scriptblock] $ImagePaths = { param([int[]] $ids) , [EchoTools.PcBusyNative]::ImagePaths($ids) },
        $Except = $null,
        $Ignore = $null)
  if ($SteamAppId) {
    try { $appId = [int64] (& $SteamAppId) } catch { return "steam: unreadable ($($_.Exception.Message))" }
  } else { $appId = 0 }
  if ($NotificationState) {
    try { $state = [int] (& $NotificationState) } catch { return "fullscreen: unreadable ($($_.Exception.Message))" }
    if ($QunsBusyStates.ContainsKey($state)) { return "fullscreen: $($QunsBusyStates[$state])" }
  }
  $listedPaths = $null
  if ($GameList) {
    try {
      $listedPaths = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
      $listedNames = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
      foreach ($entry in @(& $GameList)) {
        [void] $listedPaths.Add($entry)
        [void] $listedNames.Add([IO.Path]::GetFileNameWithoutExtension($entry))
      }
    } catch { return "gamelist: unreadable ($($_.Exception.Message))" }
  }
  try {
    $processes = [Diagnostics.Process]::GetProcesses()
    if ($Ignore) { $processes = @($processes | Where-Object { -not $Ignore.Owns([int] $_.Id) }) }
    $paths = & $ImagePaths ([int[]] $processes.Id)
    if ($paths.Count -ne $processes.Count) { throw "$($paths.Count) paths for $($processes.Count) processes" }
  } catch { return "processes: unreadable ($($_.Exception.Message))" }

  if ($NamePattern) {
    foreach ($p in $processes) {
      if ($p.ProcessName -match $NamePattern) { return "name: $($p.ProcessName) (pid $($p.Id))" }
    }
  }
  if ($EditorPath) {
    $editorName = [IO.Path]::GetFileNameWithoutExtension($EditorPath)
    for ($i = 0; $i -lt $processes.Count; $i++) {
      $p = $processes[$i]
      if ($p.ProcessName -ne $editorName) { continue }
      $path = $paths[$i]
      if (-not $path) { $path = (Get-CimInstance Win32_Process -Filter "ProcessId=$($p.Id)" -ErrorAction SilentlyContinue).ExecutablePath }
      if ($path -ieq $EditorPath -and -not ($Except -and $Except.Owns([int] $p.Id))) { return "editor: $path (pid $($p.Id))" }
    }
  }
  $devToolRuns = $false
  if ($SteamappsMarker) {
    for ($i = 0; $i -lt $processes.Count; $i++) {
      $path = $paths[$i]
      if (-not $path -or $path.IndexOf($SteamappsMarker, [StringComparison]::OrdinalIgnoreCase) -lt 0) { continue }
      if ($path -match $PcBusyDevTools) { $devToolRuns = $true; continue }
      return "steamapps: $path (pid $($processes[$i].Id))"
    }
  }
  if ($appId -ne 0 -and -not $devToolRuns) { return "steam: RunningAppID $appId" }
  if ($listedPaths -and $listedPaths.Count) {
    for ($i = 0; $i -lt $processes.Count; $i++) {
      $p = $processes[$i]
      $path = $paths[$i]
      if ($path -match $PcBusyDevTools -or $path -ieq $PcBusyMetaApp) { continue }
      if ($path) { if ($listedPaths.Contains($path)) { return "gamelist: $path (pid $($p.Id))" } }
      elseif ($listedNames.Contains($p.ProcessName)) { return "gamelist: $($p.ProcessName) (pid $($p.Id), path unreadable)" }
    }
  }
  $null
}

function Wait-PcBusyState([hashtable] $inputs, [bool] $wantBusy, [int] $limitMs = 2000) {
  $clock = [Diagnostics.Stopwatch]::StartNew()
  while ($true) {
    $reason = Get-PcBusy @inputs
    if ([bool] $reason -eq $wantBusy) { return @{ Reason = $reason; Ms = $clock.ElapsedMilliseconds } }
    if ($clock.ElapsedMilliseconds -ge $limitMs) { return @{ Reason = $reason; Ms = $null } }
    Start-Sleep -Milliseconds 100
  }
}

function Test-PcBusyProduction {
  $failures = @()
  foreach ($name in 'echovr', 'EchoVR-Win64') {
    if ($name -notmatch $PcBusyGamePattern) { $failures += "production pattern misses $name" }
  }
  foreach ($name in 'game-Fake', 'EchoVR_Launcher', 'notepad', 'EchoConstruct') {
    if ($name -match $PcBusyGamePattern) { $failures += "production pattern matches $name" }
  }
  $absent = 'Software\EchoPcBusyAbsent'
  $denied = [Microsoft.Win32.Registry]::LocalMachine
  try { $appId = Get-SteamRunningAppId; if ($appId -isnot [int64]) { $failures += "Steam reader returned $($appId.GetType().Name)" } }
  catch { $failures += "Steam reader threw: $($_.Exception.Message)" }
  try { $state = Get-NotificationState; if ($state -lt 1 -or $state -gt 7) { $failures += "notification state $state is outside 1..7" } }
  catch { $failures += "notification reader threw: $($_.Exception.Message)" }
  try { $listed = @(Get-WindowsGameList); if (@($listed | Where-Object { $_ -isnot [string] }).Count) { $failures += 'game list holds non-strings' } }
  catch { $failures += "game list reader threw: $($_.Exception.Message)" }
  $ownPath = [Diagnostics.Process]::GetCurrentProcess().MainModule.FileName
  $readPath = [EchoTools.PcBusyNative]::ImagePaths([int[]] @($PID))[0]
  if ($readPath -ine $ownPath) { $failures += "path reader read '$readPath' for this process, want '$ownPath'" }
  try { if ((Get-SteamRunningAppId -SubKey $absent) -ne 0) { $failures += 'absent Steam key is not 0' } }
  catch { $failures += "absent Steam key threw: $($_.Exception.Message)" }
  try { if (@(Get-WindowsGameList -SubKey $absent).Count) { $failures += 'absent game list is not empty' } }
  catch { $failures += "absent game list threw: $($_.Exception.Message)" }
  try { [void] (Get-SteamRunningAppId -Hive $denied -SubKey 'SAM\SAM'); $failures += 'HKLM\SAM\SAM was readable, so the denied cases below test nothing real' }
  catch { }
  Write-Host ("pc_busy production: pattern, readers (RunningAppID {0}, notification state {1}, {2} listed games), path reader, absent keys" -f $appId, $state, $listed.Count)
  $failures
}

function Test-PcBusyRunAsScript([hashtable] $clear) {
  $failures = @()
  $plantedSteam = $clear.Clone(); $plantedSteam.SteamAppId = { 1422450 }
  $badPattern = $clear.Clone(); $badPattern.NamePattern = '('
  $cases = @(
    @{ Label = 'clear'; Inputs = $clear; Rc = 0; Want = 'clear' },
    @{ Label = 'planted steam arm'; Inputs = $plantedSteam; Rc = 1; Want = 'BUSY: steam: RunningAppID 1422450' },
    @{ Label = 'evaluation error'; Inputs = $badPattern; Rc = 2; Want = 'BUSY: pc_busy error (' })
  foreach ($case in $cases) {
    $global:LASTEXITCODE = -1
    $out = @(& $PSCommandPath -PcBusyInputs $case.Inputs)
    $rc = $global:LASTEXITCODE
    $text = $out -join ' | '
    if ($rc -eq $case.Rc -and $out.Count -eq 1 -and $text.StartsWith($case.Want)) { Write-Host "PASS pc_busy: run as a script, $($case.Label): exit $rc, $text" }
    else { $failures += "run as a script, $($case.Label): exit $rc, output '$text'; want exit $($case.Rc) and '$($case.Want)...'" }
  }

  # Production inputs in a fresh process, the way another script runs it: the answer must match the exit code.
  $powershell = (Get-Process -Id $PID).Path
  $out = @(& $powershell -NoProfile -NonInteractive -File $PSCommandPath)
  $rc = $LASTEXITCODE
  $text = $out -join ' | '
  if (($rc -eq 0 -and $text -eq 'clear') -or ($rc -eq 1 -and $out.Count -eq 1 -and $text.StartsWith('BUSY: '))) { Write-Host "PASS pc_busy: powershell -File: exit $rc, $text" }
  else { $failures += "powershell -File: exit $rc, output '$text'; want exit 0 and 'clear', or exit 1 and 'BUSY: ...'" }

  $quoted = $PSCommandPath.Replace("'", "''")
  $out = @(& $powershell -NoProfile -NonInteractive -Command ". '$quoted'; 'defined: ' + [bool] (Get-Command Get-PcBusy -CommandType Function -ErrorAction SilentlyContinue)")
  $rc = $LASTEXITCODE
  $text = $out -join ' | '
  if ($rc -eq 0 -and $text -eq 'defined: True') { Write-Host "PASS pc_busy: dot-sourced: no output, no exit, Get-PcBusy defined" }
  else { $failures += "dot-sourced: exit $rc, output '$text'; want exit 0 and only 'defined: True'" }
  $failures
}

function Invoke-PcBusySelfTest([string] $scratch) {
  $clock = [Diagnostics.Stopwatch]::StartNew()
  $now = Get-PcBusy
  Write-Host ("pc_busy now: {0} ({1} ms first call over {2} processes; not a check)" -f $(if ($now) { $now } else { 'clear' }), $clock.ElapsedMilliseconds, [Diagnostics.Process]::GetProcesses().Count)
  $callMs = foreach ($n in 1..3) { $clock.Restart(); [void] (Get-PcBusy); $clock.ElapsedMilliseconds }
  $medianMs = ($callMs | Sort-Object)[1]

  if (-not $scratch) {
    $scratch = if ($env:ECHO_TEST_TMP) { $env:ECHO_TEST_TMP } else { Join-Path ([IO.Path]::GetPathRoot($PSScriptRoot)) 'b\scratch' }
  }
  $dir = Join-Path $scratch "pc_busy_selftest_$PID"
  $fakeGame = Join-Path $dir 'game-Fake.exe'
  $fakeSteamGame = Join-Path $dir 'steamapps-fake\common\FakeGame\FakeGame.exe'
  $fakeDevTool = Join-Path $dir 'steamapps-fake\common\sbox\sbox-dev.exe'
  $fakeEditor = Join-Path $dir 'EchoConstruct.exe'
  $fakeListed = Join-Path $dir 'gamelist-fake\FakeListed.exe'
  $listedHere = { @($fakeListed) }.GetNewClosure()
  $listedElsewhere = { @('X:\gamelist-fake-elsewhere\FakeListed.exe') }
  $noPaths = { param([int[]] $ids) , (New-Object string[] $ids.Count) }
  $clear = @{ NamePattern = '^game-Fake$'; SteamAppId = { 0 }; SteamappsMarker = '\steamapps-fake\common\'
              EditorPath = $fakeEditor; NotificationState = { 5 }; GameList = { @() } }
  $cases = @(
    @{ Label = 'name'; Exe = $fakeGame; Want = 'name: ' },
    @{ Label = 'steam'; Inject = @{ SteamAppId = { 1422450 } }; Want = 'steam: RunningAppID 1422450' },
    @{ Label = 'steamapps'; Exe = $fakeSteamGame; Want = 'steamapps: ' },
    @{ Label = 's&box editor from Steam'; Exe = $fakeDevTool; Inject = @{ SteamAppId = { 590830 } }; Want = $null },
    @{ Label = 'editor'; Exe = $fakeEditor; Want = 'editor: ' },
    @{ Label = 'editor owned by -Except'; Exe = $fakeEditor; Except = $true; Want = $null },
    @{ Label = 'name of a process -Ignore owns'; Exe = $fakeGame; Ignore = $true; Want = $null },
    @{ Label = 'fullscreen D3D'; Inject = @{ NotificationState = { 3 } }; Want = 'fullscreen: QUNS_RUNNING_D3D_FULL_SCREEN' },
    @{ Label = 'fullscreen busy'; Inject = @{ NotificationState = { 2 } }; Want = 'fullscreen: QUNS_BUSY' },
    @{ Label = 'gamelist by path'; Exe = $fakeListed; Inject = @{ GameList = $listedHere }; Want = "gamelist: $fakeListed" },
    @{ Label = 'gamelist by name'; Exe = $fakeListed; Inject = @{ GameList = $listedElsewhere; ImagePaths = $noPaths }; Want = 'gamelist: FakeListed (pid ' },
    @{ Label = 'gamelist readable path elsewhere'; Exe = $fakeListed; Inject = @{ GameList = $listedElsewhere }; Want = $null },
    @{ Label = 'gamelist, the Meta app'; Inject = @{ GameList = { @($PcBusyMetaApp) }; ImagePaths = { param([int[]] $ids) , [string[]] @($ids | ForEach-Object { $PcBusyMetaApp }) } }; Want = $null },
    @{ Label = 'gamelist, a Client.exe elsewhere'; Inject = @{ GameList = { @('D:\Games\Client.exe') }; ImagePaths = { param([int[]] $ids) , [string[]] @($ids | ForEach-Object { 'D:\Games\Client.exe' }) } }; Want = 'gamelist: D:\Games\Client.exe' },
    @{ Label = 'steam unreadable (thrown)'; Inject = @{ SteamAppId = { throw 'access denied' } }; Want = 'steam: unreadable' },
    @{ Label = 'steam unreadable (HKLM\SAM\SAM denied)'; Inject = @{ SteamAppId = { Get-SteamRunningAppId -Hive ([Microsoft.Win32.Registry]::LocalMachine) -SubKey 'SAM\SAM' } }; Want = 'steam: unreadable' },
    @{ Label = 'steam absent'; Inject = @{ SteamAppId = { Get-SteamRunningAppId -SubKey 'Software\EchoPcBusyAbsent' } }; Want = $null },
    @{ Label = 'fullscreen unreadable'; Inject = @{ NotificationState = { throw 'HRESULT 0x80004005' } }; Want = 'fullscreen: unreadable' },
    @{ Label = 'gamelist unreadable (HKLM\SAM\SAM denied)'; Inject = @{ GameList = { Get-WindowsGameList -Hive ([Microsoft.Win32.Registry]::LocalMachine) -SubKey 'SAM\SAM' } }; Want = 'gamelist: unreadable' },
    @{ Label = 'gamelist absent'; Inject = @{ GameList = { Get-WindowsGameList -SubKey 'Software\EchoPcBusyAbsent' } }; Want = $null },
    @{ Label = 'processes unreadable'; Inject = @{ ImagePaths = { param([int[]] $ids) throw 'denied' } }; Want = 'processes: unreadable' })
  $failures = 0
  $checks = 2
  $started = @()
  # A guard polls every 2 s; a call slower than that is a broken detector, not a slow one.
  if ($medianMs -gt 2000) { Write-Host "FAIL pc_busy: one call took $medianMs ms (median of 3: $($callMs -join ', ') ms), limit 2000 ms"; $failures++ }
  else { Write-Host "PASS pc_busy: one call took $medianMs ms (median of 3: $($callMs -join ', ') ms), limit 2000 ms" }
  foreach ($problem in @(Test-PcBusyProduction)) { Write-Host "FAIL pc_busy: $problem"; $failures++ }
  $checks += 5
  foreach ($problem in @(Test-PcBusyRunAsScript $clear)) { Write-Host "FAIL pc_busy: $problem"; $failures++ }
  try {
    foreach ($exe in $fakeGame, $fakeSteamGame, $fakeDevTool, $fakeEditor, $fakeListed) { New-Item -ItemType Directory -Force (Split-Path -Parent $exe) | Out-Null }
    $sleeper = Join-Path $dir 'sleeper.exe'
    # Sleepers exit by themselves, so a selftest killed mid-run leaves nothing behind for long.
    Add-Type -OutputAssembly $sleeper -OutputType WindowsApplication -TypeDefinition 'public static class Sleeper { public static void Main() { System.Threading.Thread.Sleep(120000); } }'
    foreach ($copy in $fakeGame, $fakeSteamGame, $fakeDevTool, $fakeEditor, $fakeListed) { Copy-Item -LiteralPath $sleeper -Destination $copy }

    $checks++
    $before = Get-PcBusy @clear
    if ($before) { Write-Host "FAIL pc_busy: clear inputs reported busy: $before"; $failures++ }

    foreach ($case in $cases) {
      $inputs = $clear.Clone()
      if ($case.Inject) { foreach ($key in $case.Inject.Keys) { $inputs[$key] = $case.Inject[$key] } }
      $process = if ($case.Exe) { Start-Process -FilePath $case.Exe -PassThru -WindowStyle Hidden }
      if ($process) { $started += $process }
      if ($case.Except -or $case.Ignore) {
        $inputs[$(if ($case.Except) { 'Except' } else { 'Ignore' })] = [pscustomobject] @{ OwnedPid = $process.Id } |
          Add-Member -PassThru -MemberType ScriptMethod -Name Owns -Value { param([int] $id) $id -eq $this.OwnedPid }
      }
      $checks++
      if ($case.Want) {
        $trip = Wait-PcBusyState $inputs $true
        if ($trip.Ms -ne $null -and $trip.Reason.StartsWith($case.Want)) {
          Write-Host ("PASS pc_busy: {0} tripped in {1} ms: {2}" -f $case.Label, $trip.Ms, $trip.Reason)
        } elseif ($trip.Ms -ne $null) {
          Write-Host "FAIL pc_busy: $($case.Label) wanted '$($case.Want)...', got '$($trip.Reason)'"; $failures++
        } else {
          Write-Host "FAIL pc_busy: $($case.Label) not detected within 2 s"; $failures++
        }
      } else {
        if ($process) { Start-Sleep -Milliseconds 300 }
        $reason = Get-PcBusy @inputs
        if ($reason) { Write-Host "FAIL pc_busy: $($case.Label) tripped: $reason"; $failures++ }
        else { Write-Host "PASS pc_busy: $($case.Label) is clear" }
      }

      if ($process) { $process.Kill(); $process.WaitForExit() }
      $checks++
      if ((Wait-PcBusyState $clear $false).Ms -eq $null) { Write-Host "FAIL pc_busy: $($case.Label) still busy 2 s after it cleared"; $failures++ }
    }
  } catch {
    Write-Host "FAIL pc_busy: selftest error: $($_.Exception.Message)"; $failures++
  } finally {
    foreach ($process in $started) { if (-not $process.HasExited) { $process.Kill(); $process.WaitForExit() } }
    Remove-Item -Recurse -Force -LiteralPath $dir -ErrorAction SilentlyContinue
  }
  Write-Host ("pc_busy selftest: {0}" -f $(if ($failures -eq 0) { "PASS, $checks checks" } else { "FAIL, $failures failures in $checks checks" }))
  if ($failures -eq 0) { 0 } else { 1 }
}

if ($PcBusySelfTest) { exit (Invoke-PcBusySelfTest $PcBusyScratch) }

# Run instead of dot-sourced, the file answers for itself: defining functions and exiting 0 would read as "clear".
if ($MyInvocation.InvocationName -ne '.') {
  $ErrorActionPreference = 'Stop'
  try { $busyReason = Get-PcBusy @PcBusyInputs }
  catch { Write-Output "BUSY: pc_busy error ($($_.Exception.Message))"; exit 2 }
  if ($busyReason) { Write-Output "BUSY: $busyReason"; exit 1 }
  Write-Output 'clear'
  exit 0
}

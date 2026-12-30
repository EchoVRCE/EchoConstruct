# Watches a long hidden run (the guidewalk) by its log: a heartbeat line every -BeatSeconds with the log's
# size and the process's CPU seconds, and when the log stops growing for -StallSeconds, a minidump of the
# process (thread stacks; -Full for all memory) to open in Visual Studio or WinDbg. Rising CPU with a quiet
# log is work; flat CPU is a wait. Ends when the process exits.
#   tools\stall_watch.ps1 -Log <file> -ExePath <full path of the .exe> -DumpDir <dir> [-StallSeconds 120] [-BeatSeconds 60]
param(
  [Parameter(Mandatory = $true)] [string] $Log,
  [Parameter(Mandatory = $true)] [string] $ExePath,
  [Parameter(Mandatory = $true)] [string] $DumpDir,
  [int]    $StallSeconds = 120,
  [int]    $BeatSeconds = 60,
  [int]    $MaxDumps = 3,
  [int]    $StartSeconds = 300,
  [switch] $Full
)

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class StallDump {
    [DllImport("dbghelp.dll", SetLastError = true)]
    static extern bool MiniDumpWriteDump(IntPtr process, uint pid, SafeFileHandle file, uint type,
                                         IntPtr exception, IntPtr user, IntPtr callback);
    public static bool Write(System.Diagnostics.Process p, string path, uint type) {
        using (var file = new System.IO.FileStream(path, System.IO.FileMode.Create)) {
            return MiniDumpWriteDump(p.Handle, (uint)p.Id, file.SafeFileHandle, type, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero);
        }
    }
}
'@

# MiniDumpWithFullMemory, or thread info + handle data + memory the stacks point at.
$dumpType = if ($Full) { [uint32] 0x2 } else { [uint32] (0x1000 -bor 0x4 -bor 0x40) }
$wanted = [System.IO.Path]::GetFullPath($ExePath)
New-Item -ItemType Directory -Force $DumpDir | Out-Null

$process = $null
$startBy = (Get-Date).AddSeconds($StartSeconds)
while (-not $process -and (Get-Date) -lt $startBy) {
  $process = Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $wanted } | Select-Object -First 1
  if (-not $process) { Start-Sleep -Seconds 2 }
}
if (-not $process) { "stall_watch: no process from $wanted started within $StartSeconds s"; exit 2 }
$null = $process.Handle   # held open so the exit code stays readable

$lastSize = -1
$lastGrowth = Get-Date
$nextBeat = Get-Date
$dumps = 0
while (-not $process.HasExited) {
  $size = if (Test-Path $Log) { (Get-Item $Log).Length } else { 0 }
  if ($size -ne $lastSize) { $lastSize = $size; $lastGrowth = Get-Date }
  $quiet = ((Get-Date) - $lastGrowth).TotalSeconds
  if ((Get-Date) -ge $nextBeat) {
    $process.Refresh()
    "{0:s} heartbeat pid {1}: log {2} B, quiet {3:N0} s, cpu {4:N1} s" -f (Get-Date), $process.Id, $size, $quiet, $process.TotalProcessorTime.TotalSeconds
    $nextBeat = (Get-Date).AddSeconds($BeatSeconds)
  }
  if ($quiet -ge $StallSeconds -and $dumps -lt $MaxDumps) {
    $path = Join-Path $DumpDir ("{0}_{1}_{2:yyyyMMdd_HHmmss}.dmp" -f [System.IO.Path]::GetFileNameWithoutExtension($wanted), $process.Id, (Get-Date))
    $written = [StallDump]::Write($process, $path, $dumpType)
    "{0:s} STALL: log quiet {1:N0} s; minidump {2} {3}" -f (Get-Date), $quiet, $path, $(if ($written) { "written" } else { "FAILED" })
    $dumps++
    $lastGrowth = Get-Date   # another dump only after another full quiet window
  }
  Start-Sleep -Seconds 5
}
"{0:s} exited with code {1}" -f (Get-Date), $process.ExitCode

# Dot-source into a launch runner. Everything the runner prints or writes passes the deny rule
# (privacy_deny.txt, beside this file); game.log is read only through an allow-list.
$PrivacyDenyTokens = @(Get-Content -LiteralPath (Join-Path $PSScriptRoot "privacy_deny.txt") | Where-Object { $_ -and -not $_.StartsWith("#") })
if ($PrivacyDenyTokens.Count -eq 0) { throw "privacy_filter.ps1: privacy_deny.txt lists no tokens" }
$PrivacyDeny = "(?i)" + (($PrivacyDenyTokens | ForEach-Object { [regex]::Escape($_) }) -join "|")
$PrivacyTextExtensions = ".log", ".txt", ".tsv", ".csv", ".json", ".ini", ".xml", ".md", ".cfg"

if (-not ("EchoPrivacy.FilteredPump" -as [type])) {
  Add-Type -TypeDefinition @"
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.RegularExpressions;
namespace EchoPrivacy {
  public static class FilteredPump {
    // The child's stdout and stderr reach disk only line by line through the deny pattern; no raw copy exists.
    public static Process Start(string file, string arguments, string workingDirectory, string stdoutPath, string stderrPath, string deny) {
      Regex denied = new Regex(deny);
      ProcessStartInfo info = new ProcessStartInfo(file, arguments);
      info.WorkingDirectory = workingDirectory;
      info.UseShellExecute = false;
      info.CreateNoWindow = true;
      info.RedirectStandardOutput = true;
      info.RedirectStandardError = true;
      StreamWriter outWriter = new StreamWriter(stdoutPath, false, new UTF8Encoding(false));
      StreamWriter errWriter = new StreamWriter(stderrPath, false, new UTF8Encoding(false));
      Process p = new Process();
      p.StartInfo = info;
      p.OutputDataReceived += (s, e) => Pump(e.Data, outWriter, denied);
      p.ErrorDataReceived += (s, e) => Pump(e.Data, errWriter, denied);
      try { p.Start(); } catch { outWriter.Dispose(); errWriter.Dispose(); throw; }
      p.BeginOutputReadLine();
      p.BeginErrorReadLine();
      return p;
    }
    static void Pump(string line, StreamWriter writer, Regex denied) {
      if (line == null) { writer.Dispose(); return; }
      if (!denied.IsMatch(line)) { writer.WriteLine(line); writer.Flush(); }
    }
  }
}
"@
}

function Safe([string[]]$lines, [string]$Deny = $PrivacyDeny) {
  foreach ($l in $lines) { foreach ($part in ("$l" -split "\r?\n")) { if ($part -notmatch $Deny) { $part } } }
}
# The pipeline form, for a whole runner body: & { ... } *>&1 | Out-Safe
function Out-Safe([string]$Deny = $PrivacyDeny) { process { Safe @("$_") $Deny } }
# Copies a text file line by line through the deny filter; returns how many lines it dropped.
function Safe-Copy([string]$src, [string]$dst, [string]$Deny = $PrivacyDeny) {
  $lines = [IO.File]::ReadAllLines($src)
  $kept = @(Safe $lines $Deny)
  New-Item -ItemType Directory -Force (Split-Path -Parent $dst) | Out-Null
  [IO.File]::WriteAllLines($dst, [string[]]$kept)
  $lines.Count - $kept.Count
}
# Start-Process with its streams redirected, but filtered: wait with $p.WaitForExit() (no timeout) before reading the files.
function Start-FilteredProcess([string]$FilePath, [string[]]$ArgumentList, [string]$WorkingDirectory, [string]$StdoutPath, [string]$StderrPath, [string]$Deny = $PrivacyDeny) {
  [EchoPrivacy.FilteredPump]::Start($FilePath, ($ArgumentList -join " "), $WorkingDirectory, $StdoutPath, $StderrPath, $Deny)
}
# game.log's allow-listed lines (SimpleMatch, case-sensitive), deny-filtered, as "L<n>: <line>".
function Allowed-GameLines([string]$path, [string[]]$Allow, [string]$Deny = $PrivacyDeny) {
  if (-not $Allow) { return }
  Safe @(Select-String -LiteralPath $path -SimpleMatch -CaseSensitive -Pattern $Allow -EA SilentlyContinue | ForEach-Object { "L{0}: {1}" -f $_.LineNumber, $_.Line }) $Deny
}
# After a rung: every game.log under $dir becomes its allow-listed excerpt and every other text file is deny-filtered in place,
# so the run folder holds no raw line however the runner that wrote it was built.
function Protect-RunDir([string]$dir, [string[]]$Allow, [string]$Deny = $PrivacyDeny) {
  foreach ($f in Get-ChildItem -LiteralPath $dir -Recurse -File -EA SilentlyContinue) {
    if ($f.Name -eq "game.log") { [IO.File]::WriteAllLines($f.FullName, [string[]]@(Allowed-GameLines $f.FullName $Allow $Deny)) }
    elseif ($PrivacyTextExtensions -contains $f.Extension.ToLower()) { Safe-Copy $f.FullName $f.FullName $Deny | Out-Null }
  }
}

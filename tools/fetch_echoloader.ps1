# Fetches EchoLoader at the commit pinned in third_party\echoloader\UPSTREAM.txt into the git-ignored
# third_party\echoloader\upstream\, verifies the commit, and reports whether a licence file has appeared.
# The next CMake configure then builds the echoloader_dbgcore target (<build>\loader\dbgcore.dll).
#
#   tools\fetch_echoloader.ps1
#
# Upstream has no licence file at the pin. The fetched source is never committed; the built dbgcore.dll is
# bundled with its author's permission (PERMISSION.txt, UPSTREAM.txt "redistribute: yes").
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$dir = Join-Path $root 'third_party\echoloader'
$pin = @{}
foreach ($line in Get-Content (Join-Path $dir 'UPSTREAM.txt')) {
  if ($line -match '^(\w+):\s*(.*)$') { $pin[$Matches[1]] = $Matches[2].Trim() }
}
if ($pin['commit'] -notmatch '^[0-9a-f]{40}$') { throw "UPSTREAM.txt has no 40-hex commit" }

$dest = Join-Path $dir 'upstream'
if (-not (Test-Path (Join-Path $dest '.git'))) {
  New-Item -ItemType Directory -Force $dest | Out-Null
  git -C $dest init -q
  git -C $dest remote add origin $pin['url']
}
git -C $dest fetch -q --depth 1 origin $pin['commit']
if ($LASTEXITCODE -ne 0) { throw "fetching $($pin['commit']) from $($pin['url']) failed" }
git -C $dest checkout -q --detach FETCH_HEAD
$head = (git -C $dest rev-parse HEAD).Trim()
if ($head -ne $pin['commit']) { throw "fetched $head, pinned $($pin['commit'])" }

$licences = @(Get-ChildItem -LiteralPath $dest -File | Where-Object { $_.Name -match '^(LICEN[CS]E|COPYING)' })
if ($licences.Count -eq 0) {
  Write-Output "EchoLoader $head fetched; no licence file (UPSTREAM.txt license: $($pin['license']); redistribute: $($pin['redistribute']))."
} else {
  foreach ($file in $licences) {
    $sha = (Get-FileHash -Algorithm SHA256 -LiteralPath $file.FullName).Hash.ToLowerInvariant()
    Write-Output "EchoLoader $head fetched; licence file $($file.Name) sha256 $sha. Record it in UPSTREAM.txt before bundling."
  }
}

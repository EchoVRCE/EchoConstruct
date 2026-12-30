# Checks a packaged EchoConstruct (the zip, or its staged EchoConstruct folder): required files present, the
# fonts and UI text the exe reads well-formed, ui\<table>.d fragments equal to the tree's data\ui, no test binaries, nothing from tools\package\game_derived.txt and
# no stock position or value in any file (tools\check_game_tables.py), no machine path in any file, every file in
# MANIFEST.txt with its sha256, every exe/dll importing only system DLLs or DLLs shipped beside it, and the solved
# lighting fits (bake\derived_lighting) complete, current and tied to the staged EchoConstruct.exe's fit key marker,
# with the approvals and gather digests checked by the build the package was staged from.
#   tools\check_package.ps1 -Path <zip|folder> -BuildDir <build> -Corpus <game corpus>
#                                                               PACKAGE CHECK PASS, or FAIL lines and exit 1
#   tools\check_package.ps1 -WriteManifest -Path <folder> -Version <v>   writes <folder>\MANIFEST.txt
#   tools\check_package.ps1 -WriteZip <zip> -Path <folder>     zips <folder> under its own name, '/' separators
#   tools\check_package.ps1 -SelfTest                           fake packages: the clean one passes, each mutant fails
#   tools\check_package.ps1 -SelfTest -Plant                    checks a fake package holding a game-derived file
param(
  [string]$Path = "",
  [string]$BuildDir = "",
  [string]$Corpus = "",
  [switch]$NoGameData,   # instead of -Corpus: the gather digests stay unchecked
  [switch]$WriteManifest,
  [string]$WriteZip = "",
  [string]$Version = "0.0.0",
  [switch]$SelfTest,
  [string]$Arm = "*",   # only the self-test's fake packages of this name
  [switch]$Plant
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

# Every file the exe reads at run time (each line names its reader).
$fonts = @("ui\Inter-Regular.ttf", "ui\Inter-SemiBold.ttf", "ui\JetBrainsMono-Regular.ttf", "ui\lucide.ttf")   # theme.cpp apply_theme
$uiText = "ui\ui_text.tsv"                                                                                  # theme.cpp load_ui_text
$findingText = "ui\finding_text.tsv"                                                                        # finding_text.cpp load_finding_text
# Both tables also read every .tsv of <table>.d beside them (finding_text.cpp text_fragments).
$fragmentTables = @($uiText, $findingText)
$treeUi = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\data\ui"))
$required = @("EchoConstruct.exe", "echoconstruct-mcp.exe", "script_check.exe", "mod_load.exe", "make_kits.exe", "make_templates.exe",
  "LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.txt", "README.md", "docs\USER_GUIDE.md", "docs\HOSTING_CUSTOM_MAPS.md", "MANIFEST.txt",
  "loader\EchoMapLoader.dll", "loader\EvrMapLoader.dll", "EchoConstructTestStart.dll",   # Play needs the second and third
  "data\kits\recipes", "data\modes", "data\ui\kiosk_wiring.tsv", "data\ui\library_kiosks.tsv", "data\ui\new_screens.tsv", "data\bake_calibration.tsv",   # generated_content, controller_kits, bake_job
  "templates\graphs",                                                                            # graph_panel
  "script\catalog", "script\script_exit_pins.tsv", "script\script_events.tsv", "script\scripts",   # script_export, NodeCatalog::load
  "level_roster.tsv", "symbol_pool.txt", "level_names.json", "echo_symbols.tsv", "level_session_roles.tsv", "level_script_streams.tsv") + $fonts + $fragmentTables         # app_main fill_default_name_files
$dropped = @("nevr_setup.exe")   # nEVR left with 0.3.0
$redistNames = '^(vcruntime|msvcp|concrt|vccorlib|vcomp|vcamp|mfc)\d|^ucrtbased\.dll$'
# The nevr-runtime plugin ABI the loader DLL must export. NevrPluginShutdown must be absent: nevr never unloads a
# plugin without it, and an unload would leave the plugin's detours pointing into freed code.
$pluginExports = @("NevrPluginGetInfo", "NevrPluginInitEx", "NevrPluginGetApiVersion", "NevrPluginGetCapabilities")
# Files generated from the stock levels by make_kits / make_templates: whatever their values, they never ship.
# A kit starts with its key alone; tube_shared.tsv, whose rows name kits, has more columns.
$generatedHeaders = @(@{ Start = '\Akit\t[^\t\r\n]+[\r\n]'; What = "a kit (make_kits output)" },
                      @{ Start = '\A# EditorMk2 map template'; What = "a map template (make_templates output)" },
                      @{ Start = '\Asolved_lighting\t'; What = "a light-solver table" })
# The light-solver tables the package ships (CMakeLists.txt): approximate values our solver fitted to
# the stock levels, not game files (NOTICE). Exactly these paths skip the generated-header and stock-value scans;
# a solver table anywhere else, or under another name, still fails.
$shippedSolverTables = @("bake\solved_lighting\mpl_arena_a.tsv",
  "bake\solved_lighting\mpl_combat_celebration_room_orange.tsv",
  "bake\solved_lighting\mpl_combat_fission_cargobay.tsv", "bake\solved_lighting\mpl_combat_fission_pantheon.tsv",
  "bake\solved_lighting\mpl_combat_gauss.tsv", "bake\solved_lighting\mpl_combat_war_room.tsv",
  "bake\solved_lighting\mpl_lobby_b2.tsv", "bake\solved_lighting\mpl_lobby_b_arena.tsv",
  "bake\solved_lighting\mpl_lobby_b_combat.tsv", "bake\solved_lighting\mpl_tutorial_air_brake.tsv",
  "bake\solved_lighting\mpl_tutorial_arena.tsv", "bake\solved_lighting\mpl_tutorial_boost.tsv",
  "bake\solved_lighting\mpl_tutorial_hands.tsv", "bake\solved_lighting\mpl_tutorial_lobby.tsv",
  "bake\solved_lighting\mpl_tutorial_micro_thrusters.tsv",
  "bake\solved_lighting\older\mpl_arena_a.tsv",
  "bake\solved_lighting\older\mpl_combat_celebration_room_orange.tsv",
  "bake\solved_lighting\older\mpl_combat_fission_cargobay.tsv",
  "bake\solved_lighting\older\mpl_combat_fission_pantheon.tsv",
  "bake\solved_lighting\older\mpl_combat_gauss.tsv",
  "bake\solved_lighting\older\mpl_combat_war_room.tsv",
  "bake\solved_lighting\older\mpl_lobby_b2.tsv",
  "bake\solved_lighting\older\mpl_lobby_b_arena.tsv",
  "bake\solved_lighting\older\mpl_lobby_b_combat.tsv",
  "bake\solved_lighting\older\mpl_tutorial_air_brake.tsv",
  "bake\solved_lighting\older\mpl_tutorial_arena.tsv",
  "bake\solved_lighting\older\mpl_tutorial_boost.tsv",
  "bake\solved_lighting\older\mpl_tutorial_hands.tsv",
  "bake\solved_lighting\older\mpl_tutorial_lobby.tsv",
  "bake\solved_lighting\older\mpl_tutorial_micro_thrusters.tsv")

function Read-UInt16([byte[]]$b, [int]$at) { [BitConverter]::ToUInt16($b, $at) }
function Read-UInt32([byte[]]$b, [int]$at) { [BitConverter]::ToUInt32($b, $at) }

function Read-PeImage([string]$file) {
  $b = [IO.File]::ReadAllBytes($file)
  if ($b.Length -lt 0x40 -or $b[0] -ne 0x4D -or $b[1] -ne 0x5A) { return $null }
  $pe = [BitConverter]::ToInt32($b, 0x3C)
  if ($pe -lt 0 -or $pe + 24 -gt $b.Length -or (Read-UInt32 $b $pe) -ne 0x4550) { return $null }
  $optional = $pe + 24
  return @{ Bytes = $b; SectionCount = Read-UInt16 $b ($pe + 6); SectionTable = $optional + (Read-UInt16 $b ($pe + 20))
            Dirs = $optional + $(if ((Read-UInt16 $b $optional) -eq 0x20B) { 112 } else { 96 }) }
}

function Get-PeOffset($image, [uint32]$rva) {
  $b = $image.Bytes
  for ($i = 0; $i -lt $image.SectionCount; $i++) {
    $s = $image.SectionTable + 40 * $i
    $va = Read-UInt32 $b ($s + 12)
    $span = [Math]::Max((Read-UInt32 $b ($s + 8)), (Read-UInt32 $b ($s + 16)))
    if ($rva -ge $va -and $rva -lt $va + $span) { return [int]($rva - $va + (Read-UInt32 $b ($s + 20))) }
  }
  return -1
}

function Read-PeString($image, [uint32]$rva) {
  $at = Get-PeOffset $image $rva
  if ($at -lt 0) { return $null }
  $end = [Array]::IndexOf($image.Bytes, [byte]0, $at)
  if ($end -lt 0) { return $null }
  return [Text.Encoding]::ASCII.GetString($image.Bytes, $at, $end - $at)
}

function Get-PeImports([string]$file) {
  $image = Read-PeImage $file
  if ($null -eq $image) { return $null }
  $b = $image.Bytes
  $names = New-Object System.Collections.Generic.List[string]
  # import directory (entry 1, 20-byte descriptors, name at +12) and delay-load directory (entry 13, 32-byte, name at +4)
  foreach ($table in @(@(1, 20, 12), @(13, 32, 4))) {
    $rva = Read-UInt32 $b ($image.Dirs + 8 * $table[0])
    if ($rva -eq 0) { continue }
    $at = Get-PeOffset $image $rva
    while ($at -ge 0 -and $at + $table[1] -le $b.Length) {
      $nameRva = Read-UInt32 $b ($at + $table[2])
      if ($nameRva -eq 0) { break }
      $name = Read-PeString $image $nameRva
      if ($null -eq $name) { break }
      $names.Add($name.ToLowerInvariant())
      $at += $table[1]
    }
  }
  return ,$names.ToArray()
}

# The export directory's (entry 0) name table, case kept: export names are case-sensitive.
function Get-PeExports([string]$file) {
  $image = Read-PeImage $file
  if ($null -eq $image) { return $null }
  $b = $image.Bytes
  $names = New-Object System.Collections.Generic.List[string]
  $rva = Read-UInt32 $b $image.Dirs
  $at = if ($rva -eq 0) { -1 } else { Get-PeOffset $image $rva }
  if ($at -ge 0 -and $at + 40 -le $b.Length) {
    $count = Read-UInt32 $b ($at + 24)
    $table = Get-PeOffset $image (Read-UInt32 $b ($at + 32))
    for ($i = 0; $table -ge 0 -and $i -lt $count -and $table + 4 * $i + 4 -le $b.Length; $i++) {
      $name = Read-PeString $image (Read-UInt32 $b ($table + 4 * $i))
      if ($null -ne $name) { $names.Add($name) }
    }
  }
  return ,$names.ToArray()
}

function Get-RelativeFiles([string]$root) {
  $prefix = $root.TrimEnd('\').Length + 1
  Get-ChildItem -LiteralPath $root -Recurse -File | ForEach-Object { $_.FullName.Substring($prefix) } | Sort-Object
}

function Read-GameDerived {
  $list = Join-Path $PSScriptRoot "package\game_derived.txt"
  foreach ($line in [IO.File]::ReadAllLines($list)) {
    if ($line -match '^\s*(#|$)') { continue }
    $pattern, $reason = $line -split "`t", 2
    $regex = [regex]::Escape($pattern).Replace('\*\*/', '(.*/)?').Replace('\*\*', '.*').Replace('\*', '[^/]*')
    [pscustomobject]@{ Regex = "^$regex$"; Pattern = $pattern; Reason = $reason }
  }
}

function Write-PackageManifest([string]$root, [string]$version) {
  # The portable self-test reads the dbgcore line; since 0.1.13 no package carries the old loader.
  $lines = @("EchoConstruct $version win64", "dbgcore: not bundled (nevr-runtime loads loader\EchoMapLoader.dll)", "# sha256`tbytes`tpath")
  foreach ($rel in Get-RelativeFiles $root) {
    if ($rel -eq "MANIFEST.txt") { continue }
    $full = Join-Path $root $rel
    $lines += "{0}`t{1}`t{2}" -f (Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash.ToLowerInvariant(), (Get-Item -LiteralPath $full).Length, $rel
  }
  [IO.File]::WriteAllLines((Join-Path $root "MANIFEST.txt"), $lines)
}

# Strings in a shipped binary that tie it to one machine: a drive-letter path, a profile folder, this
# machine's user name or source tree. Both 8-bit and UTF-16 text are searched; the first hits are returned.
# A drive path needs one whole folder name after the root, so chance byte runs in code do not match.
$machineStringPattern = '(?<![A-Za-z0-9])[A-Za-z]:[\\/][A-Za-z0-9_$. ()-]{2,40}[\\/][\x20-\x7E]{0,40}|[\\/]Users[\\/][\x20-\x7E]{1,40}'
# A text file has no chance byte runs, so a one-letter folder (D:/b/notes.md) counts there too.
$machineTextPattern = '(?<![A-Za-z0-9])[A-Za-z]:[\\/][A-Za-z0-9_$. ()-]{1,40}[\\/][A-Za-z0-9_$.()-][\x20-\x7E]{0,40}'
function Get-TextViews([byte[]]$bytes) {
  $views = @([Text.Encoding]::GetEncoding(28591).GetString($bytes), [Text.Encoding]::Unicode.GetString($bytes))
  if ($bytes.Length -gt 1) { $views += [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1) }
  return $views
}

function Find-MachineStrings([string]$file, [switch]$Text) {
  $views = Get-TextViews ([IO.File]::ReadAllBytes($file))
  $needles = @()
  if ($env:USERNAME -and $env:USERNAME.Length -ge 3) { $needles += [regex]::Escape($env:USERNAME) }
  $repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..")).TrimEnd('\')
  foreach ($folder in $repoRoot, $BuildDir.TrimEnd('\')) {
    # A shorter path would match chance bytes in a program.
    if ($folder.Length -gt 7) { $needles += ([regex]::Escape($folder) -replace '\\\\', '[\\/]') + '(?![A-Za-z0-9])' }
  }
  # GitHub's runners: D:\a\<repository>\, D:\a\_temp\. Microsoft's own runtime DLLs name D:\a\_work\, the PCs they were built on.
  $needles += '(?<![A-Za-z0-9])[A-Z]:[\\/]a[\\/](?!_work[\\/])[A-Za-z0-9_.-]{2,40}[\\/]'
  $pattern = $machineStringPattern + '|' + (($needles | ForEach-Object { "(?i:$_)" }) -join '|')
  if ($Text) { $pattern += '|' + $machineTextPattern }
  $hits = New-Object System.Collections.Generic.List[string]
  foreach ($view in $views) {
    foreach ($m in [regex]::Matches($view, $pattern)) {
      if (-not $hits.Contains($m.Value)) { $hits.Add($m.Value) }
      if ($hits.Count -ge 20) { return $hits.ToArray() }
    }
  }
  return $hits.ToArray()
}

# Where this user publishes (CDN_UPLOAD_DESIGN R3.2): an R2 account endpoint or r2.dev host of any account, and the
# packaging user's own target, read from both settings inis and $env:ECHO_PUBLISH_TARGET_NEEDLES
# ("account=<32 hex>,bucket=<name>,host=<host>"). The account id and the hosts are plain needles. A bucket name counts
# only next to a host, or before a non-empty prefix: a bucket called "maps" must never match the editor's own v1/maps/.
$publishTarget = $null
function Read-PublishTarget {
  $target = @{ Accounts = @(); Hosts = @(); Buckets = @() }
  foreach ($folder in "EchoConstruct", "EchoEditor") {
    if (-not $env:LOCALAPPDATA) { break }
    $ini = Join-Path $env:LOCALAPPDATA "$folder\echo_editor_publish_cdn.ini"
    if (-not (Test-Path -LiteralPath $ini)) { continue }
    $fields = @{}
    foreach ($line in [IO.File]::ReadAllLines($ini)) {
      if ($line -match '^(remote\.[a-z_]+)=(.*)$') { $fields[$Matches[1]] = $Matches[2].Trim() }
    }
    if ($fields["remote.account_id"]) { $target.Accounts += $fields["remote.account_id"] }
    foreach ($url in @($fields["remote.public_url"], $fields["remote.endpoint"])) {
      if ($url -and $url -match '^[A-Za-z]+://([^/:?#]+)') { $target.Hosts += $Matches[1] }
    }
    if ($fields["remote.bucket"]) { $target.Buckets += @{ Name = $fields["remote.bucket"]; Prefix = "$($fields["remote.prefix"])" } }
  }
  if ($env:ECHO_PUBLISH_TARGET_NEEDLES) {
    foreach ($entry in $env:ECHO_PUBLISH_TARGET_NEEDLES.Split(",")) {
      $pair = $entry.Split("=", 2)
      if ($pair.Count -ne 2 -or -not $pair[1].Trim()) { continue }
      $value = $pair[1].Trim()
      switch ($pair[0].Trim()) {
        "account" { $target.Accounts += $value }
        "bucket"  { $target.Buckets += @{ Name = $value; Prefix = "" } }
        "host"    { $target.Hosts += $value }
      }
    }
  }
  $target.Accounts = @($target.Accounts | Where-Object { $_ -match '^[0-9A-Fa-f]{32}$' } | Sort-Object -Unique)
  $target.Hosts = @($target.Hosts | Where-Object { $_.Length -ge 8 -and $_.Contains(".") -and -not $_.Contains("<") } | Sort-Object -Unique)
  return $target
}

function Get-PublishTargetPattern {
  if ($null -eq $script:publishTarget) { $script:publishTarget = Read-PublishTarget }
  $target = $script:publishTarget
  $parts = @('[0-9a-f]{32}\.(?:eu\.|fedramp\.)?r2\.cloudflarestorage\.com', 'pub-[0-9a-f]{32}\.r2\.dev')
  $parts += @($target.Accounts | ForEach-Object { [regex]::Escape($_) })
  $parts += @($target.Hosts | ForEach-Object { [regex]::Escape($_) })
  foreach ($bucket in $target.Buckets) {
    $name = [regex]::Escape($bucket.Name)
    $parts += @($target.Accounts | ForEach-Object { "$name\.$([regex]::Escape($_))\." })
    $parts += "\.r2\.cloudflarestorage\.com/$name/"
    $parts += @($target.Hosts | ForEach-Object { "$([regex]::Escape($_))/$name/" })
    if ($bucket.Prefix) { $parts += "/$name/$([regex]::Escape($bucket.Prefix))" }
  }
  return "(?i)" + ($parts -join "|")
}

function Find-PublishTargetStrings([string]$file, [string]$pattern) {
  $hits = New-Object System.Collections.Generic.List[string]
  foreach ($view in (Get-TextViews ([IO.File]::ReadAllBytes($file)))) {
    foreach ($m in [regex]::Matches($view, $pattern)) {
      if (-not $hits.Contains($m.Value)) { $hits.Add($m.Value) }
      if ($hits.Count -ge 3) { return $hits.ToArray() }
    }
  }
  return $hits.ToArray()
}

# Values of the game-derived tables (stock graph literals, stock script positions) inside a shipped binary:
# tools\check_game_tables.py, which reads them from this source tree.
function Find-GameTableValues([string[]]$binaries) {
  if (-not $binaries.Count) { return @() }
  if (-not (Get-Command python -ErrorAction SilentlyContinue)) { return @("FAIL game tables: python is not on PATH, so the binaries were not scanned") }
  $out = @(& python -I (Join-Path $PSScriptRoot "check_game_tables.py") @binaries 2>&1 | ForEach-Object { "$_" })
  $hits = @($out | Where-Object { $_ -like "FAIL *" })
  if ($LASTEXITCODE -ne 0 -and -not $hits.Count) { return @("FAIL game tables: check_game_tables.py exited $LASTEXITCODE`: $($out -join ' ')") }
  return $hits
}

function Normalize-Text([string]$text) { return ($text -replace "`r`n", "`n").TrimEnd() }

# A text file: no NUL in its first 8 KB (fonts, images and binaries have them).
function Test-IsText([string]$file) {
  $stream = [IO.File]::OpenRead($file)
  try {
    $head = New-Object byte[] ([Math]::Min(8192, $stream.Length))
    [void]$stream.Read($head, 0, $head.Length)
  } finally { $stream.Close() }
  return [Array]::IndexOf($head, [byte]0) -lt 0
}

# An sfnt font as stb_truetype reads it: a TrueType/OpenType signature and a table directory holding the tables
# ImGui needs, each inside the file. Empty when it is well-formed, else why not.
function Test-FontFile([string]$file) {
  $b = [IO.File]::ReadAllBytes($file)
  if ($b.Length -lt 12) { return "too short ($($b.Length) bytes)" }
  $signature = [BitConverter]::ToUInt32($b, 0)
  if (@(0x00000100, 0x4F54544F, 0x65757274) -notcontains $signature) { return "not a TrueType/OpenType font" }
  $count = $b[4] * 256 + $b[5]
  if (12 + 16 * $count -gt $b.Length) { return "its table directory runs past the end" }
  $tables = @{}
  for ($i = 0; $i -lt $count; $i++) {
    $at = 12 + 16 * $i
    $tag = [Text.Encoding]::ASCII.GetString($b, $at, 4)
    $offset = [uint32]$b[$at + 8] * 16777216 + [uint32]$b[$at + 9] * 65536 + [uint32]$b[$at + 10] * 256 + $b[$at + 11]
    $length = [uint32]$b[$at + 12] * 16777216 + [uint32]$b[$at + 13] * 65536 + [uint32]$b[$at + 14] * 256 + $b[$at + 15]
    if ($offset + $length -gt $b.Length) { return "table $tag runs past the end" }
    $tables[$tag] = $true
  }
  foreach ($tag in "cmap", "head", "hhea", "hmtx", "maxp") {
    if (-not $tables.ContainsKey($tag)) { return "it has no $tag table" }
  }
  return ""
}

# ui_text.tsv as load_ui_text reads it: key<TAB>text rows; the editor links url.nevr_releases from Game setup.
function Test-UiText([string]$file) {
  $rows = 0
  foreach ($line in [IO.File]::ReadAllLines($file)) {
    if ($line -eq "" -or $line.StartsWith("#")) { continue }
    if ($line.IndexOf("`t") -lt 1) { return "a row has no key<TAB>text: '$($line.Substring(0, [Math]::Min(60, $line.Length)))'" }
    $rows++
  }
  if ($rows -eq 0) { return "it has no rows" }
  if (-not ([IO.File]::ReadAllLines($file) | Where-Object { $_.StartsWith("url.nevr_releases`t") })) { return "it has no url.nevr_releases row" }
  return ""
}

function Read-Rows([string]$file) { return (@([IO.File]::ReadAllLines($file) | Where-Object { -not $_.StartsWith("#") }) -join "`n") }

# Each staged ui\<table>.d holds exactly the fragments of the tree's data\ui\<table>.d, row for row; only the comments
# stay behind (v0.2.1 shipped neither folder: 93 rows of user-facing text fell back to raw keys).
function Test-UiFragments([string]$root) {
  $failures = New-Object System.Collections.Generic.List[string]
  if (-not (Test-Path -LiteralPath $treeUi -PathType Container)) { return @("FAIL ui fragments: no $treeUi to check the staged fragments against") }
  foreach ($table in $fragmentTables) {
    $folder = [IO.Path]::ChangeExtension($table, ".d")
    $source = Join-Path $treeUi ([IO.Path]::GetFileName($folder))
    $staged = Join-Path $root $folder
    $want = @{}
    if (Test-Path -LiteralPath $source) { foreach ($f in Get-ChildItem -LiteralPath $source -File -Filter "*.tsv") { $want[$f.Name] = $f.FullName } }
    $have = @{}
    if (Test-Path -LiteralPath $staged) { foreach ($f in Get-ChildItem -LiteralPath $staged -File -Filter "*.tsv") { $have[$f.Name] = $f.FullName } }
    foreach ($name in $want.Keys | Sort-Object) {
      if (-not $have.ContainsKey($name)) { $failures.Add("FAIL ui fragments: $folder\$name missing (data\ui has it)"); continue }
      if ((Read-Rows $have[$name]) -cne (Read-Rows $want[$name])) {
        $failures.Add("FAIL ui fragments: $folder\$name differs from data\ui\$([IO.Path]::GetFileName($folder))\$name")
      }
    }
    foreach ($name in $have.Keys | Sort-Object) {
      if (-not $want.ContainsKey($name)) { $failures.Add("FAIL ui fragments: $folder\$name is not in data\ui") }
    }
  }
  return $failures.ToArray()
}

# Stock positions and values (kit anchors, template placements, light-solver rows) written in a text file.
function Find-GameValuesInText([string]$root, [string[]]$texts) {
  if (-not $texts.Count) { return @() }
  if (-not (Get-Command python -ErrorAction SilentlyContinue)) { return @("FAIL game values: python is not on PATH, so the text files were not scanned") }
  $list = [IO.Path]::GetTempFileName()
  try {
    [IO.File]::WriteAllLines($list, $texts)
    $out = @(& python -I (Join-Path $PSScriptRoot "check_game_tables.py") --text --list $list 2>&1 | ForEach-Object { "$_" })
  } finally { Remove-Item -LiteralPath $list -Force }
  $hits = @($out | Where-Object { $_ -like "FAIL *" } | ForEach-Object { $_.Replace("$($root.TrimEnd('\'))\", "") })
  if ($LASTEXITCODE -ne 0 -and -not $hits.Count) { return @("FAIL game values: check_game_tables.py --text exited $LASTEXITCODE`: $($out -join ' ')") }
  return $hits
}

# The solved lighting fits (LIGHTING-FIT-SHIP 4.6). bake\derived_lighting holds exactly the fits its fits.tsv names,
# for exactly the package's level_roster.tsv, solved under the package's '*' law row by the key scheme, fit method,
# light baker and fit code the staged EchoConstruct.exe was built with (its marker, tools\check_fit_marker.ps1).
$fitsDir = "bake\derived_lighting"
$deterministicFitCodes = @("BAKE.LIGHTING.UNUSABLE_STOCK", "BAKE.LIGHTING.NO_STOCK_LIGHTMAP")   # ui/derived_lighting.hpp kDeterministicFitRefusals; lighting_ship_codes_pin reads this line
$fitHeaderKeys = @("key_scheme", "law_key", "law_row_sha256", "fit_method", "baker", "fit_code", "fit_code_proof")
$fitColumns = @("level", "outcome", "stock_lightmap_sha256", "file", "attempts", "code", "gather_digest")
$lightingFields = @("method", "level", "stock_lightmap_sha256", "law_sha256", "samples", "gather_digest", "even_ev", "odd_ev", "assignment")   # lighting_sidecar_text
$approvalColumns = @("level", "law_key", "approved_on", "reason")
$fitNotes = New-Object System.Collections.Generic.List[string]

# Dot-sourced in this function's scope: the script's own parameters ($Exe, $SelfTest) stay out of this script's.
function Read-ExeFitKeyMarkers([string]$binary) {
  . (Join-Path $PSScriptRoot "check_fit_marker.ps1")
  return @(Read-FitKeyMarkers ([IO.File]::ReadAllBytes($binary)))
}

# A tab-separated table: '#' lines and blank lines skipped, the first other line names the columns, every row has
# exactly that many fields. Rows are hashtables by column name, with the file line number in Line.
function Read-TsvTable([string]$file, [string]$label, [string[]]$needColumns, $failures) {
  $columns = $null
  $rows = New-Object System.Collections.Generic.List[hashtable]
  $n = 0
  foreach ($line in [IO.File]::ReadAllLines($file)) {
    $n++
    if ($line -eq "" -or $line.StartsWith("#")) { continue }
    $fields = $line.Split("`t")
    if ($null -eq $columns) {
      $columns = $fields
      foreach ($column in $needColumns) {
        if ($columns -cnotcontains $column) { $failures.Add("FAIL fits: $label has no $column column (line $n)") }
      }
      continue
    }
    if ($fields.Count -ne $columns.Count) {
      $failures.Add("FAIL fits: $label line $n has $($fields.Count) fields, its column line has $($columns.Count)")
      continue
    }
    $row = @{ Line = $n }
    for ($i = 0; $i -lt $columns.Count; $i++) { $row[$columns[$i]] = $fields[$i] }
    $rows.Add($row)
  }
  if ($null -eq $columns) { $failures.Add("FAIL fits: $label has no column line") }
  return ,$rows
}

function Get-TextSha256([string]$text) {
  $sha = [Security.Cryptography.SHA256]::Create()
  try { return (($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($text)) | ForEach-Object { $_.ToString("x2") }) -join "") }
  finally { $sha.Dispose() }
}

function Test-ShippedFits([string]$root, [string[]]$files) {
  $failures = New-Object System.Collections.Generic.List[string]
  foreach ($rel in $files) {
    $inFits = $rel.StartsWith("$fitsDir\", [StringComparison]::OrdinalIgnoreCase)
    if (-not $inFits -and ($rel -like "*.lighting" -or "\$rel" -like "*\derived_lighting\*")) {
      $failures.Add("FAIL fits: $rel is a lighting fit outside $fitsDir")
    }
  }

  $exe = Join-Path $root "EchoConstruct.exe"
  $marker = $null
  if (Test-Path -LiteralPath $exe) {
    $markers = @(Read-ExeFitKeyMarkers $exe)
    if ($markers.Count -eq 0) { $failures.Add("FAIL fits: EchoConstruct.exe carries no fit key marker") }
    elseif ($markers.Count -gt 1) { $failures.Add("FAIL fits: EchoConstruct.exe carries $($markers.Count) fit key markers, not one") }
    else { $marker = $markers[0] }
  }

  $manifestPath = Join-Path $root "$fitsDir\fits.tsv"
  if (-not (Test-Path -LiteralPath $manifestPath)) { $failures.Add("FAIL fits: $fitsDir\fits.tsv missing"); return $failures.ToArray() }

  $header = @{}
  $beforeHeader = $failures.Count
  $n = 0
  foreach ($line in [IO.File]::ReadAllLines($manifestPath)) {
    $n++
    if ($line -cnotmatch '^#([a-z0-9_]+)\t(.*)$') { continue }
    if ($fitHeaderKeys -cnotcontains $Matches[1]) { $failures.Add("FAIL fits: fits.tsv line $n has an unknown header #$($Matches[1])") }
    elseif ($header.ContainsKey($Matches[1])) { $failures.Add("FAIL fits: fits.tsv line $n repeats the header #$($Matches[1])") }
    else { $header[$Matches[1]] = $Matches[2] }
  }
  foreach ($key in $fitHeaderKeys) {
    if (-not $header.ContainsKey($key)) { $failures.Add("FAIL fits: fits.tsv has no #$key header") }
  }
  foreach ($key in "law_key", "law_row_sha256", "fit_code") {
    if ($header.ContainsKey($key) -and $header[$key] -cnotmatch '^[0-9a-f]{64}$') { $failures.Add("FAIL fits: fits.tsv's #$key is not 64 lower-case hex digits") }
  }
  foreach ($key in "fit_method", "baker") {
    if ($header.ContainsKey($key) -and $header[$key] -notmatch '^[0-9]+$') { $failures.Add("FAIL fits: fits.tsv's #$key is not a number") }
  }
  if ($header.ContainsKey("fit_code_proof") -and $header["fit_code_proof"] -cnotmatch '^(batch|proof [!-~]+ [!-~]+ byte-identical)$') {
    $failures.Add("FAIL fits: fits.tsv's #fit_code_proof is neither 'batch' nor 'proof <level> <stages> byte-identical'")
  }
  if ($failures.Count -gt $beforeHeader) { return $failures.ToArray() }

  if ($null -ne $marker) {
    if ($marker.Scheme -cne $header["key_scheme"]) { $failures.Add("FAIL fits: solved under key scheme $($header["key_scheme"]), this EchoConstruct.exe uses key scheme $($marker.Scheme)") }
    if ($marker.FitMethod -ne $header["fit_method"]) { $failures.Add("FAIL fits: solved with fit method $($header["fit_method"]), this EchoConstruct.exe is fit method $($marker.FitMethod)") }
    if ($marker.Baker -ne $header["baker"]) { $failures.Add("FAIL fits: solved with light baker $($header["baker"]), this EchoConstruct.exe is light baker $($marker.Baker)") }
    if ($marker.FitCode -cne $header["fit_code"]) {
      $failures.Add("FAIL fits: the shipped lighting was solved by fit code $($header["fit_code"]), this EchoConstruct.exe was built from fit code $($marker.FitCode)")
    }
  }

  $calibration = Join-Path $root "data\bake_calibration.tsv"
  if (Test-Path -LiteralPath $calibration) {
    $lawRows = @([IO.File]::ReadAllLines($calibration) | ForEach-Object { $_.Trim() } | Where-Object { $_.StartsWith("*`t") })
    if ($lawRows.Count -ne 1) { $failures.Add("FAIL fits: data\bake_calibration.tsv has $($lawRows.Count) '*' rows, not one") }
    elseif ((Get-TextSha256 $lawRows[0]) -cne $header["law_row_sha256"]) {
      $failures.Add("FAIL fits: the '*' row of data\bake_calibration.tsv is not the one the fits were solved under (fits.tsv #law_row_sha256)")
    }
  }

  $roster = New-Object System.Collections.Generic.HashSet[string]
  $rosterPath = Join-Path $root "level_roster.tsv"
  if (Test-Path -LiteralPath $rosterPath) {
    foreach ($line in [IO.File]::ReadAllLines($rosterPath)) {
      if ($line -eq "" -or $line.StartsWith("#")) { continue }
      $fields = $line.Split("`t")
      if ($fields.Count -ge 2 -and $fields[1]) { [void]$roster.Add($fields[1]) }
    }
    if ($roster.Count -eq 0) { $failures.Add("FAIL fits: level_roster.tsv lists no level") }
  }

  $rows = Read-TsvTable $manifestPath "fits.tsv" $fitColumns $failures
  $byLevel = @{}
  foreach ($row in $rows) {
    if ($byLevel.ContainsKey($row.level)) { $failures.Add("FAIL fits: fits.tsv lists $($row.level) twice (line $($row.Line))"); continue }
    $byLevel[$row.level] = $row
    if (-not $roster.Contains($row.level)) { $failures.Add("FAIL fits: fits.tsv lists $($row.level), which is not in level_roster.tsv") }
  }
  foreach ($level in $roster) {
    if (-not $byLevel.ContainsKey($level)) { $failures.Add("FAIL fits: $level is in level_roster.tsv but not in fits.tsv") }
  }

  $approvals = @{}
  $approvalsPath = Join-Path $root "$fitsDir\unsolved_approved.tsv"
  if (Test-Path -LiteralPath $approvalsPath) {
    foreach ($approval in (Read-TsvTable $approvalsPath "unsolved_approved.tsv" $approvalColumns $failures)) {
      if ($approvals.ContainsKey($approval.level)) { $failures.Add("FAIL fits: unsolved_approved.tsv approves $($approval.level) twice"); continue }
      if ($approval.approved_on -notmatch '^[0-9]{4}-[0-9]{2}-[0-9]{2}$' -or -not "$($approval.reason)".Trim()) {
        $failures.Add("FAIL fits: unsolved_approved.tsv line $($approval.Line) needs an approval date (YYYY-MM-DD) and a reason")
        continue
      }
      $approvals[$approval.level] = $approval
    }
  }

  $allowed = @{ "$fitsDir\fits.tsv".ToLowerInvariant() = $true; "$fitsDir\unsolved_approved.tsv".ToLowerInvariant() = $true }
  $fitted = 0
  $withLightmap = 0
  foreach ($row in $rows) {
    $level = $row.level
    if ($row.outcome -ne "no_stock_lightmap") { $withLightmap++ }
    switch -CaseSensitive ($row.outcome) {
      "fitted" {
        $fitted++
        if ($row.stock_lightmap_sha256 -cnotmatch '^[0-9a-f]{64}$') { $failures.Add("FAIL fits: $level is fitted but names no stock lightmap digest"); break }
        # One file per level (ui::lighting_file_name): levels that share a stock lightmap never share a fit file.
        if ($level -cnotmatch '^[A-Za-z0-9_-]+$') { $failures.Add("FAIL fits: $level is fitted but its level id cannot name a fit file"); break }
        $expected = "{0}-{1}-m{2}-{3}.lighting" -f $level.ToLowerInvariant(), $row.stock_lightmap_sha256.Substring(0, 32), $header["fit_method"], $header["law_key"].Substring(0, 16)
        if ($row.file -cne $expected) { $failures.Add("FAIL fits: $level's fit is named $($row.file); its level, digest and key name it $expected"); break }
        $rel = "$fitsDir\$expected"
        $allowed[$rel.ToLowerInvariant()] = $true
        $full = Join-Path $root $rel
        if (-not (Test-Path -LiteralPath $full)) { $failures.Add("FAIL fits: $level's fit $rel is missing"); break }
        $fields = @{}
        foreach ($line in [IO.File]::ReadAllLines($full)) {
          $key, $value = $line.Split("=", 2)
          if ($lightingFields -cnotcontains $key -or $fields.ContainsKey($key) -or $null -eq $value) {
            $failures.Add("FAIL fits: $rel has a line a lighting fit does not carry: '$($line.Substring(0, [Math]::Min(60, $line.Length)))'")
            continue
          }
          $fields[$key] = $value
        }
        foreach ($key in $lightingFields) {
          if (-not $fields.ContainsKey($key)) { $failures.Add("FAIL fits: $rel has no $key field") }
        }
        if ($fields.level -and $fields.level -cne $level) { $failures.Add("FAIL fits: $rel is the fit of $($fields.level), but its row is $level") }
        if ($fields.stock_lightmap_sha256 -and $fields.stock_lightmap_sha256 -cne $row.stock_lightmap_sha256) {
          $failures.Add("FAIL fits: $rel was fitted to another stock lightmap than $level's row names")
        }
        if ($fields.law_sha256 -and $fields.law_sha256 -cne $header["law_key"]) { $failures.Add("FAIL fits: $rel was fitted under another law key than fits.tsv's #law_key") }
        if ($fields.method -and $fields.method -ne $header["fit_method"]) { $failures.Add("FAIL fits: $rel was fitted with fit method $($fields.method), fits.tsv says $($header["fit_method"])") }
        if ($row.gather_digest -cnotmatch '^[0-9a-f]{64}$') { $failures.Add("FAIL fits: $level is fitted but its fits.tsv row records no gather digest") }
        elseif ($fields.gather_digest -and $fields.gather_digest -cne $row.gather_digest) {
          $failures.Add("FAIL fits: $rel's gather digest is not the one $level's fits.tsv row records")
        }
      }
      "refused" {
        if ($deterministicFitCodes -cnotcontains $row.code) { $failures.Add("FAIL fits: $level refused with $($row.code), which is not a deterministic refusal") }
        elseif ($row.attempts -notmatch '^[0-9]+$' -or [int]$row.attempts -lt 2) {
          $failures.Add("FAIL fits: $level refused after $($row.attempts) attempt(s); a refusal ships only when a second attempt reproduces it")
        }
      }
      "unsolved" {
        $approval = $approvals[$level]
        if ($null -eq $approval) {
          $failures.Add("FAIL fits: $level is unsolved and not approved; re-run tools\ship_lighting_fits.ps1, or add it to data\derived_lighting\unsolved_approved.tsv")
        } elseif ($approval.law_key -cne $header["law_key"]) {
          $failures.Add("FAIL fits: approval for $level was given under another law key")
        } else {
          $fitNotes.Add("APPROVED fits: $level ships unsolved ($($approval.reason))")
        }
      }
      "no_stock_lightmap" {
        if ($row.stock_lightmap_sha256 -ne "-") { $failures.Add("FAIL fits: $level has no stock lightmap but names a digest") }
      }
      "solved" {
        $rel = "bake\solved_lighting\$level.tsv"
        if ($row.file -cne "$level.tsv") { $failures.Add("FAIL fits: $level is solved but names $($row.file), not its solved lighting file $level.tsv") }
        elseif (-not (Test-Path -LiteralPath (Join-Path $root $rel) -PathType Leaf)) { $failures.Add("FAIL fits: $level is solved by $rel, which is not in the package") }
      }
      default { $failures.Add("FAIL fits: $level has the outcome '$($row.outcome)', which is not fitted, solved, refused, unsolved or no_stock_lightmap") }
    }
  }
  foreach ($level in $approvals.Keys) {
    $row = $byLevel[$level]
    if ($null -eq $row) { $failures.Add("FAIL fits: $level is approved to ship unsolved, but fits.tsv does not list it") }
    elseif ($row.outcome -ne "unsolved") { $failures.Add("FAIL fits: $level is approved to ship unsolved, but fits.tsv says $($row.outcome)") }
  }
  if ($fitted -eq 0) { $failures.Add("FAIL fits: 0 fitted levels") }
  if ($withLightmap -eq 0) { $failures.Add("FAIL fits: no level in fits.tsv has a stock lightmap") }
  foreach ($rel in $files) {
    if ($rel.StartsWith("$fitsDir\", [StringComparison]::OrdinalIgnoreCase) -and -not $allowed.ContainsKey($rel.ToLowerInvariant())) {
      $failures.Add("FAIL fits: $rel is not a fit fits.tsv lists")
    }
  }
  return $failures.ToArray()
}

# P1's approval reader (bake_calib_tests --check-approvals) and the gather digests of every fitted level against the
# game corpus (lighting_ship_tooling_tests --gather-digest --shipped), run on the staged fits. The tools must come
# from the build the package was staged from: its EchoConstruct.exe is the staged one, byte for byte.
function Invoke-FitTool([string]$exe, [string[]]$arguments) {
  if ($script:fakeFitTool) { return & $script:fakeFitTool $exe $arguments }
  # Windows PowerShell turns a native stderr line into a terminating error under "Stop"; the tools warn on stderr.
  $ErrorActionPreference = "Continue"
  $lines = @(& $exe @arguments 2>&1 | ForEach-Object { "$_" })
  return @{ Rc = $LASTEXITCODE; Lines = $lines }
}

function Test-FitsWithBuild([string]$root) {
  if (-not $BuildDir -or -not ($Corpus -or $NoGameData)) {
    return @("FAIL fits: the approvals and gather digests were not checked; give -BuildDir <the build this package was staged from> and -Corpus <game corpus>")
  }
  $builtExe = Join-Path $BuildDir "EchoConstruct.exe"
  $stagedExe = Join-Path $root "EchoConstruct.exe"
  if (-not (Test-Path -LiteralPath $builtExe)) { return @("FAIL fits: -BuildDir $BuildDir has no EchoConstruct.exe") }
  if ((Test-Path -LiteralPath $stagedExe) -and (Get-FileHash -LiteralPath $builtExe).Hash -ne (Get-FileHash -LiteralPath $stagedExe).Hash) {
    return @("FAIL fits: EchoConstruct.exe is not the one in -BuildDir; check the fits with the build the package was staged from")
  }
  $failures = New-Object System.Collections.Generic.List[string]
  $dir = Join-Path $root $fitsDir
  $tools = @(@{ Name = "bake_calib_tests.exe"; Arguments = @("--check-approvals", $dir) })
  if (-not $NoGameData) { $tools += @{ Name = "lighting_ship_tooling_tests.exe"; Arguments = @("--gather-digest", $Corpus, "--shipped", $dir) } }
  foreach ($tool in $tools) {
    $exe = Join-Path $BuildDir $tool.Name
    if (-not (Test-Path -LiteralPath $exe)) { $failures.Add("FAIL fits: -BuildDir $BuildDir has no $($tool.Name)"); continue }
    $run = Invoke-FitTool $exe $tool.Arguments
    if ($run.Rc -eq 0) { continue }
    $said = @($run.Lines | Where-Object { $_ -match '^(FAIL|NOT EVALUABLE) ' -and $_ -notmatch '^FAIL gather_digest: \d+ fitted levels checked' })
    if ($said.Count) { foreach ($line in $said) { $failures.Add($line) } }
    else { $failures.Add("FAIL fits: $($tool.Name) exited $($run.Rc): $(@($run.Lines)[-1])") }
  }
  return $failures.ToArray()
}

# privacy_check.py over the staged files: user names, profile folders, account ids, tokens and links to hosts that
# tools\privacy_allow.txt does not list. Its output names the file and the rule, never the text.
function Find-PrivateData([string]$root) {
  $ErrorActionPreference = "Continue"
  $lines = @(& python -I (Join-Path $PSScriptRoot "privacy_check.py") --package $root 2>&1 | ForEach-Object { "$_" })
  if ($LASTEXITCODE -eq 0) { return @() }
  $hits = @($lines | Where-Object { $_ -match '^PRIVACY ' } | ForEach-Object { "FAIL privacy: " + ($_ -replace '^PRIVACY +', '') })
  if ($hits.Count) { return $hits }
  return @("FAIL privacy: privacy_check.py did not run: $($lines | Select-Object -Last 1)")
}

# Addresses and notes from the game's program, and names of our reports, work packages, agents and commits.
function Find-InternalNotes([string]$root) {
  $lines = @(& python -I (Join-Path $PSScriptRoot "package\release_clean.py") --check $root 2>&1 | ForEach-Object { "$_" })
  if ($LASTEXITCODE -eq 0) { return @() }
  $hits = @($lines | Where-Object { $_ -like "FAIL *" })
  if ($hits.Count) { return $hits }
  return @("FAIL internal: release_clean.py did not run: $($lines | Select-Object -Last 1)")
}

function Test-PackageFolder([string]$root) {
  $failures = New-Object System.Collections.Generic.List[string]
  $fitNotes.Clear()
  foreach ($item in $required) {
    if (-not (Test-Path -LiteralPath (Join-Path $root $item))) { $failures.Add("FAIL missing: $item") }
  }
  foreach ($item in $dropped) {
    if (Test-Path -LiteralPath (Join-Path $root $item)) { $failures.Add("FAIL no longer shipped: $item") }
  }
  foreach ($font in $fonts) {
    $full = Join-Path $root $font
    if (-not (Test-Path -LiteralPath $full)) { continue }
    $why = Test-FontFile $full
    if ($why) { $failures.Add("FAIL font: $font does not load: $why") }
  }
  if (Test-Path -LiteralPath (Join-Path $root $uiText)) {
    $why = Test-UiText (Join-Path $root $uiText)
    if ($why) { $failures.Add("FAIL ui text: $uiText does not parse: $why") }
  }
  foreach ($line in Test-UiFragments $root) { $failures.Add($line) }
  $texts = New-Object System.Collections.Generic.List[string]
  $files = @(Get-RelativeFiles $root)
  $present = @{}
  foreach ($rel in $files) { $present[$rel.ToLowerInvariant()] = $true }
  $gameDerived = @(Read-GameDerived)
  $binaries = New-Object System.Collections.Generic.List[string]
  $targetPattern = Get-PublishTargetPattern

  foreach ($rel in $files) {
    $slashed = $rel.Replace('\', '/')
    $name = [IO.Path]::GetFileName($rel)
    $extension = [IO.Path]::GetExtension($rel).ToLowerInvariant()
    foreach ($rule in $gameDerived) {
      if ($slashed -match $rule.Regex) { $failures.Add("FAIL game-derived: $rel ($($rule.Reason))") }
    }
    if ($slashed -match '^tests/' -or $name -match '(_tests?|selftest)\.exe$') { $failures.Add("FAIL test binary: $rel") }
    if (@(".pdb", ".ilk", ".lib", ".exp", ".obj") -contains $extension) { $failures.Add("FAIL build artefact: $rel") }
    $full = Join-Path $root $rel
    foreach ($hit in @(Find-PublishTargetStrings $full $targetPattern)) { $failures.Add("FAIL publish target string '$hit' in $rel") }
    $isPe = @(".exe", ".dll") -contains $extension
    if (-not $isPe -and (Get-Item -LiteralPath $full).Length -gt 5MB) { $failures.Add("FAIL large data file (game file?): $rel") }
    $shippedSolverTable = $shippedSolverTables -contains $rel
    if (-not $isPe -and (Test-IsText $full)) {
      if (-not $shippedSolverTable) { $texts.Add($full) }
      foreach ($hit in @(Find-MachineStrings $full -Text)) { $failures.Add("FAIL machine path in ${rel}: '$hit'") }
      $text = [IO.File]::ReadAllText($full)
      foreach ($header in $generatedHeaders) {
        if (-not $shippedSolverTable -and $text -cmatch $header.Start) {
          $failures.Add("FAIL game-derived: $rel is $($header.What), made from the stock levels")
        }
      }
    }
    if (($isPe -and $name -match '(?i)^echoloader') -or $name -ieq "dbgcore.dll") {
      $failures.Add("FAIL echoloader binary: $rel (0.1.13 runs maps through nevr-runtime; the old loader never ships)")
    }
    if (-not $isPe) { continue }
    $binaries.Add($full)
    foreach ($hit in @(Find-MachineStrings $full)) { $failures.Add("FAIL machine string in ${rel}: '$hit'") }
    $imports = Get-PeImports $full
    if ($null -eq $imports) { $failures.Add("FAIL not a PE file: $rel"); continue }
    $dir = [IO.Path]::GetDirectoryName($rel)
    foreach ($dll in $imports) {
      $beside = if ($dir) { "$dir\$dll" } else { $dll }
      if ($present.ContainsKey($beside.ToLowerInvariant())) { continue }
      if ($dll -like "api-ms-win-*" -or $dll -like "ext-ms-*") { continue }
      if ($dll -notmatch $redistNames -and (Test-Path -LiteralPath (Join-Path $env:SystemRoot "System32\$dll"))) { continue }
      $failures.Add("FAIL dependency: $rel imports $dll, which is neither a Windows system DLL nor shipped beside it")
    }
  }

  $manifestPath = Join-Path $root "MANIFEST.txt"
  if (Test-Path -LiteralPath $manifestPath) {
    $manifest = [IO.File]::ReadAllLines($manifestPath)
    $listed = @{}
    foreach ($line in $manifest) {
      $fields = $line -split "`t"
      if ($fields.Count -ne 3 -or $line.StartsWith("#")) { continue }
      $listed[$fields[2].ToLowerInvariant()] = $true
      $full = Join-Path $root $fields[2]
      if (-not (Test-Path -LiteralPath $full)) { $failures.Add("FAIL manifest lists a missing file: $($fields[2])"); continue }
      if ((Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash -ne $fields[0]) { $failures.Add("FAIL manifest sha256 differs: $($fields[2])") }
    }
    foreach ($rel in $files) {
      if ($rel -ne "MANIFEST.txt" -and -not $listed.ContainsKey($rel.ToLowerInvariant())) { $failures.Add("FAIL not in manifest: $rel") }
    }
  }
  $plugin = Join-Path $root "loader\EchoMapLoader.dll"
  if (Test-Path -LiteralPath $plugin) {
    $exports = Get-PeExports $plugin
    foreach ($entry in $pluginExports) {
      if ($exports -cnotcontains $entry) { $failures.Add("FAIL plugin export: loader\EchoMapLoader.dll does not export $entry (nevr's loader calls it)") }
    }
    if ($exports -ccontains "NevrPluginShutdown") {
      $failures.Add("FAIL plugin export: loader\EchoMapLoader.dll exports NevrPluginShutdown (nevr could then unload it under live detours)")
    }
  }
  foreach ($line in @(Test-ShippedFits $root $files)) { $failures.Add($line) }
  foreach ($line in @(Test-FitsWithBuild $root)) { if ($failures -cnotcontains $line) { $failures.Add($line) } }
  foreach ($line in @(Find-PrivateData $root)) { $failures.Add($line) }
  foreach ($line in @(Find-InternalNotes $root)) { $failures.Add($line) }
  foreach ($line in @(Find-GameTableValues $binaries)) { $failures.Add($line) }
  foreach ($line in @(Find-GameValuesInText $root $texts)) { $failures.Add($line) }

  $noticesPath = Join-Path $root "THIRD_PARTY_NOTICES.txt"
  if (Test-Path -LiteralPath $noticesPath) {
    $notices = Normalize-Text ([IO.File]::ReadAllText($noticesPath))
    # EchoConstructTestStart is our own part under our own licence, not a third party's.
    foreach ($rel in $files | Where-Object { $_ -like "licenses\*" -and $_ -ne "licenses\EchoConstructTestStart\EchoConstructTestStart.txt" }) {
      $licence = Normalize-Text ([IO.File]::ReadAllText((Join-Path $root $rel)) -replace "^﻿", "")
      if ($notices.IndexOf($licence, [StringComparison]::Ordinal) -lt 0) { $failures.Add("FAIL notices: THIRD_PARTY_NOTICES.txt lacks the text of $rel") }
      # Two components can share one licence text (Apache-2.0), so the component's own heading must be there as well.
      $heading = "--- third_party/" + $rel.Substring("licenses\".Length).Replace('\', '/') + " ---"
      if ($notices.IndexOf($heading, [StringComparison]::Ordinal) -lt 0) { $failures.Add("FAIL notices: THIRD_PARTY_NOTICES.txt has no section for $rel; run python tools\third_party_notices.py") }
    }
  }
  return $failures.ToArray()
}

# ZipFile.CreateFromDirectory on .NET Framework (PowerShell 5.1) writes '\' into entry names; the zip format
# requires '/', and other unzip tools warn or extract flat files named "EchoConstruct\...".
function Write-PackageZip([string]$folder, [string]$zip, [string]$separator = "/") {
  $folder = [IO.Path]::GetFullPath($folder).TrimEnd('\')
  $base = Split-Path -Leaf $folder
  if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
  $archive = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
  try {
    foreach ($file in Get-ChildItem -LiteralPath $folder -Recurse -File) {
      $entry = $base + $separator + $file.FullName.Substring($folder.Length + 1).Replace('\', $separator)
      [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file.FullName, $entry,
        [IO.Compression.CompressionLevel]::Optimal) | Out-Null
    }
  } finally { $archive.Dispose() }
}

function Test-Package([string]$target) {
  if (Test-Path -LiteralPath $target -PathType Container) { return Test-PackageFolder $target }
  $archive = [IO.Compression.ZipFile]::OpenRead($target)
  try { $backslashed = @($archive.Entries | Where-Object { $_.FullName.Contains('\') } | ForEach-Object FullName) }
  finally { $archive.Dispose() }
  if ($backslashed.Count) {
    return @("FAIL zip entry separator: $($backslashed.Count) entries use '\' (the zip format uses '/'), first: $($backslashed[0])")
  }
  $extracted = Join-Path ([IO.Path]::GetTempPath()) ("ec_pkgcheck_" + [guid]::NewGuid().ToString("N"))
  try {
    [IO.Compression.ZipFile]::ExtractToDirectory($target, $extracted)
    $top = @(Get-ChildItem -LiteralPath $extracted)
    if ($top.Count -ne 1 -or $top[0].Name -ne "EchoConstruct" -or -not $top[0].PSIsContainer) {
      return @("FAIL zip layout: expected one top folder EchoConstruct, found: " + (($top | ForEach-Object Name) -join ", "))
    }
    return Test-PackageFolder $top[0].FullName
  } finally {
    Remove-Item -LiteralPath $extracted -Recurse -Force -ErrorAction SilentlyContinue
  }
}

# A minimal PE32+ whose import directory names $imports and export directory names $exports: enough for
# Get-PeImports and Get-PeExports, not loadable.
function New-FakePe([string]$file, [string[]]$imports, [string[]]$exports = @()) {
  $b = New-Object byte[] 0x800
  $b[0] = 0x4D; $b[1] = 0x5A
  [BitConverter]::GetBytes([int]0x40).CopyTo($b, 0x3C)
  [BitConverter]::GetBytes([uint32]0x4550).CopyTo($b, 0x40)
  [BitConverter]::GetBytes([uint16]0x8664).CopyTo($b, 0x44)
  [BitConverter]::GetBytes([uint16]1).CopyTo($b, 0x46)
  [BitConverter]::GetBytes([uint16]0xF0).CopyTo($b, 0x54)
  [BitConverter]::GetBytes([uint16]0x20B).CopyTo($b, 0x58)
  [BitConverter]::GetBytes([uint32]16).CopyTo($b, 0x58 + 108)
  [BitConverter]::GetBytes([uint32]0x1000).CopyTo($b, 0x58 + 112 + 8)
  $section = 0x58 + 0xF0
  [Text.Encoding]::ASCII.GetBytes(".idata").CopyTo($b, $section)
  foreach ($at in 8, 16) { [BitConverter]::GetBytes([uint32]0x600).CopyTo($b, $section + $at) }
  [BitConverter]::GetBytes([uint32]0x1000).CopyTo($b, $section + 12)
  [BitConverter]::GetBytes([uint32]0x200).CopyTo($b, $section + 20)
  $nameAt = 20 * ($imports.Count + 1)
  for ($i = 0; $i -lt $imports.Count; $i++) {
    [BitConverter]::GetBytes([uint32](0x1000 + $nameAt)).CopyTo($b, 0x200 + 20 * $i + 12)
    [Text.Encoding]::ASCII.GetBytes($imports[$i]).CopyTo($b, 0x200 + $nameAt)
    $nameAt += $imports[$i].Length + 1
  }
  if ($exports.Count) {
    # export directory at section offset 0x200 (RVA 0x1200), its name-pointer table after the 40-byte header
    [BitConverter]::GetBytes([uint32]0x1200).CopyTo($b, 0x58 + 112)
    [BitConverter]::GetBytes([uint32]$exports.Count).CopyTo($b, 0x400 + 24)
    [BitConverter]::GetBytes([uint32]0x1228).CopyTo($b, 0x400 + 32)
    $nameAt = 0x228 + 4 * $exports.Count
    for ($i = 0; $i -lt $exports.Count; $i++) {
      [BitConverter]::GetBytes([uint32](0x1000 + $nameAt)).CopyTo($b, 0x428 + 4 * $i)
      [Text.Encoding]::ASCII.GetBytes($exports[$i]).CopyTo($b, 0x200 + $nameAt)
      $nameAt += $exports[$i].Length + 1
    }
  }
  [IO.File]::WriteAllBytes($file, $b)
}

# A minimal sfnt with the five tables Test-FontFile needs, each 4 zero bytes long.
function New-FakeFont([string]$file) {
  $tags = "cmap", "head", "hhea", "hmtx", "maxp"
  $b = New-Object byte[] (12 + 16 * $tags.Count + 4 * $tags.Count)
  [BitConverter]::GetBytes([uint32]0x00000100).CopyTo($b, 0)
  $b[5] = [byte]$tags.Count
  for ($i = 0; $i -lt $tags.Count; $i++) {
    $at = 12 + 16 * $i
    [Text.Encoding]::ASCII.GetBytes($tags[$i]).CopyTo($b, $at)
    $offset = 12 + 16 * $tags.Count + 4 * $i
    $b[$at + 10] = [byte]($offset -shr 8); $b[$at + 11] = [byte]($offset -band 0xFF); $b[$at + 15] = 4
  }
  [IO.File]::WriteAllBytes($file, $b)
}

# As package.ps1 cleans a stage.
function Clear-InternalNotes([string]$root) {
  & python -I (Join-Path $PSScriptRoot "package\release_clean.py") $root | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "release_clean.py failed on $root" }
}

function New-FakePackage([string]$root) {
  foreach ($dir in "docs", "loader", "data\kits\recipes", "data\modes", "data\scripts", "data\ui", "templates\graphs", "script\catalog",
                   "script\scripts", "ui") {
    New-Item -ItemType Directory -Force -Path (Join-Path $root $dir) | Out-Null
  }
  New-FakePe (Join-Path $root "EchoConstruct.exe") @("kernel32.dll", "vcruntime140.dll", "d3d12.dll")
  New-FakePe (Join-Path $root "echoconstruct-mcp.exe") @("kernel32.dll", "vcruntime140.dll")
  New-FakePe (Join-Path $root "script_check.exe") @("kernel32.dll", "vcruntime140.dll")
  New-FakePe (Join-Path $root "mod_load.exe") @("kernel32.dll", "vcruntime140.dll")
  New-FakePe (Join-Path $root "make_kits.exe") @("kernel32.dll", "vcruntime140.dll")
  New-FakePe (Join-Path $root "make_templates.exe") @("kernel32.dll", "vcruntime140.dll")
  foreach ($font in $fonts) { New-FakeFont (Join-Path $root $font) }
  New-FakePe (Join-Path $root "loader\EvrMapLoader.dll") @("kernel32.dll")
  New-FakePe (Join-Path $root "EchoConstructTestStart.dll") @("kernel32.dll")
  [IO.File]::WriteAllText((Join-Path $root $uiText), "# key`ttext`nurl.nevr_releases`thttps://example.org/releases`n")
  [IO.File]::WriteAllText((Join-Path $root $findingText), "# key`ttext`n")
  foreach ($table in $fragmentTables) {
    $folder = [IO.Path]::ChangeExtension($table, ".d")
    Copy-Item -LiteralPath (Join-Path $treeUi ([IO.Path]::GetFileName($folder))) -Destination (Join-Path $root $folder) -Recurse
  }
  New-FakePe (Join-Path $root "vcruntime140.dll") @("kernel32.dll")
  New-FakePe (Join-Path $root "loader\EchoMapLoader.dll") @("kernel32.dll") $pluginExports
  foreach ($file in "LICENSE", "NOTICE", "README.md", "docs\USER_GUIDE.md", "docs\HOSTING_CUSTOM_MAPS.md", "data\kits\recipes\k.tsv",
                    "data\kits\frames.tsv", "data\modes\m.tsv", "data\scripts\palette.tsv", "data\ui\kiosk_wiring.tsv", "data\ui\library_kiosks.tsv", "data\ui\new_screens.tsv",
                    "data\bake_calibration.tsv", "templates\graphs\g.graph", "script\catalog\c.tsv", "script\script_exit_pins.tsv",
                    "script\script_events.tsv", "script\scripts\s.tsv", "level_roster.tsv", "symbol_pool.txt", "level_names.json", "echo_symbols.tsv",
                    "level_session_roles.tsv", "level_script_streams.tsv") {
    [IO.File]::WriteAllText((Join-Path $root $file), "fixture $file`n")
  }
  foreach ($file in "data\kits\frames.tsv", "level_session_roles.tsv") {
    [IO.File]::WriteAllText((Join-Path $root $file), "fixture`tevidence`n")   # release_clean.py looks for the column
  }
  New-Item -ItemType Directory -Force -Path (Join-Path $root "licenses\lib") | Out-Null
  [IO.File]::WriteAllText((Join-Path $root "licenses\lib\LICENSE"), "Lib licence text`r`n")
  [IO.File]::WriteAllText((Join-Path $root "THIRD_PARTY_NOTICES.txt"), "notices`n`n--- third_party/lib/LICENSE ---`n`nLib licence text`n")
  New-FakeFits $root
  Clear-InternalNotes $root
  Write-PackageManifest $root "0.0.0"
}

# Synthetic fits for made-up levels: two fitted, one refused, one with no stock lightmap. Nothing here is a real fit.
function New-FitFixture {
  $fx = @{ Scheme = "light-fit-law/1"; FitMethod = "7"; Baker = "22"; FitCode = (Get-TextSha256 "fixture fit code")
           LawKey = (Get-TextSha256 "fixture law key"); LawRow = "*`tUncalibrated`tversion=1;fixture=law"
           Outcomes = [ordered]@{ mpl_fixture_a = "fitted"; mpl_fixture_b = "fitted"; mpl_fixture_c = "refused"; mpl_fixture_d = "no_stock_lightmap"; mpl_arena_a = "solved" }
           Sha = @{}; File = @{} }
  foreach ($level in $fx.Outcomes.Keys) {
    if ($fx.Outcomes[$level] -eq "no_stock_lightmap") { continue }
    $fx.Sha[$level] = Get-TextSha256 "fixture lightmap $level"
    $fx.File[$level] = "{0}-{1}-m{2}-{3}.lighting" -f $level, $fx.Sha[$level].Substring(0, 32), $fx.FitMethod, $fx.LawKey.Substring(0, 16)
  }
  return $fx
}

function Get-FakeMarker([string]$fitMethod, [string]$baker, [string]$fitCode) {
  return "`0ECHOFITKEY1 scheme=$($fitFixture.Scheme) fit_method=$fitMethod baker=$baker fit_code=$fitCode;`0"
}

function Set-FakeMarkers([string]$root, [string[]]$markers) {
  New-FakePe (Join-Path $root "EchoConstruct.exe") @("kernel32.dll", "vcruntime140.dll", "d3d12.dll")
  foreach ($marker in $markers) { [IO.File]::AppendAllText((Join-Path $root "EchoConstruct.exe"), $marker, [Text.Encoding]::ASCII) }
}

function New-FakeFits([string]$root) {
  $fx = $fitFixture
  $dir = Join-Path $root $fitsDir
  New-Item -ItemType Directory -Force -Path $dir | Out-Null
  Set-FakeMarkers $root @(Get-FakeMarker $fx.FitMethod $fx.Baker $fx.FitCode)
  [IO.File]::WriteAllText((Join-Path $root "data\bake_calibration.tsv"), "# fixture law`n$($fx.LawRow)`n")
  $roster = "# self_hash`tname`tparent_hash`tparent_name`tstatus`trad_hash_verified`n"
  $lines = @("# EchoConstruct shipped lighting fits. Written by tools/ship_lighting_fits.ps1; never edit by hand.",
             "#key_scheme`t$($fx.Scheme)", "#law_key`t$($fx.LawKey)", "#law_row_sha256`t$(Get-TextSha256 $fx.LawRow)",
             "#fit_method`t$($fx.FitMethod)", "#baker`t$($fx.Baker)", "#fit_code`t$($fx.FitCode)", "#fit_code_proof`tbatch",
             "level`toutcome`tstock_lightmap_sha256`tfile`tseconds`tattempts`tcode`tstages`tgather_digest`tnote")
  foreach ($level in $fx.Outcomes.Keys) {
    $roster += "0x00000000000000AB`t$level`t`t`tKNOWN`tTrue`n"
    switch ($fx.Outcomes[$level]) {
      "fitted" {
        $gather = Get-TextSha256 "fixture gather $level"
        $lines += "$level`tfitted`t$($fx.Sha[$level])`t$($fx.File[$level])`t312`t1`t-`tSampling,RowFit`t$gather`t-"
        [IO.File]::WriteAllText((Join-Path $dir $fx.File[$level]), ("method=$($fx.FitMethod)`nlevel=$level`nstock_lightmap_sha256=$($fx.Sha[$level])`n" +
          "law_sha256=$($fx.LawKey)`nsamples=1000`ngather_digest=$gather`neven_ev=0:+0.1000,1:-0.0500`nodd_ev=0:+0.0200`n" +
          "assignment=version=1;status=Calibrated;source=derived|$($fx.Sha[$level])"))
      }
      "refused" { $lines += "$level`trefused`t$($fx.Sha[$level])`t-`t41`t2`tBAKE.LIGHTING.UNUSABLE_STOCK`t-`t-`tthe stock lightmap is unusable" }
      "solved" {
        $lines += "$level`tsolved`t$($fx.Sha[$level])`t$level.tsv`t2`t1`t-`t-`t-`tcovered by data/solved_lighting/$level.tsv"
        New-Item -ItemType Directory -Force -Path (Join-Path $root "bake\solved_lighting") | Out-Null
        [IO.File]::WriteAllText((Join-Path $root "bake\solved_lighting\$level.tsv"), "solved_lighting`t1`nlevel`t$level`n")
      }
      "no_stock_lightmap" { $lines += "$level`tno_stock_lightmap`t-`t-`t0`t0`t-`t-`t-`t-" }
    }
  }
  [IO.File]::WriteAllText((Join-Path $root "level_roster.tsv"), $roster)
  [IO.File]::WriteAllText((Join-Path $dir "fits.tsv"), ($lines -join "`n") + "`n")
  [IO.File]::WriteAllText((Join-Path $dir "unsolved_approved.tsv"), "# Rows are added by hand.`nlevel`tlaw_key`tapproved_on`treason`n")
}

# Sets columns of one fits.tsv row by column name.
function Set-FakeFitRow([string]$root, [string]$level, [hashtable]$values) {
  $path = Join-Path $root "$fitsDir\fits.tsv"
  $lines = [IO.File]::ReadAllLines($path)
  $columns = ($lines | Where-Object { $_.StartsWith("level`t") }).Split("`t")
  for ($i = 0; $i -lt $lines.Count; $i++) {
    $fields = $lines[$i].Split("`t")
    if ($fields[0] -cne $level) { continue }
    foreach ($column in $values.Keys) { $fields[[Array]::IndexOf($columns, $column)] = $values[$column] }
    $lines[$i] = $fields -join "`t"
  }
  [IO.File]::WriteAllText($path, ($lines -join "`n") + "`n")
}

function Set-FakeUnsolved([string]$root, [string]$level) {
  Set-FakeFitRow $root $level @{ outcome = "unsolved"; file = "-"; attempts = "3"; code = "BAKE.LIGHTING.DERIVE"; note = "batch failed: the device was lost" }
}

function Add-FakeApproval([string]$root, [string]$level, [string]$lawKey) {
  [IO.File]::AppendAllText((Join-Path $root "$fitsDir\unsolved_approved.tsv"), "$level`t$lawKey`t2026-11-16`tfixture approval`n")
}

# The tree's own shipped fits in place of the fixture, staged where CMakeLists.txt's install rules put them, with the
# marker of the key fits.tsv was solved under. The writer's real format, not a hand-typed one, so the selftest
# cannot pass while a real stage fails. A tree without them leaves no fits.tsv, and the arm fails.
function Use-TreeFits([string]$root) {
  $tree = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
  $dir = Join-Path $root $fitsDir
  $solved = Join-Path $root "bake\solved_lighting"
  Remove-Item -LiteralPath $dir, $solved -Recurse -Force -ErrorAction SilentlyContinue
  New-Item -ItemType Directory -Force -Path $dir, $solved | Out-Null
  Get-ChildItem -LiteralPath "$tree\data\derived_lighting" -File -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -like "*.lighting" -or $_.Name -in "fits.tsv", "unsolved_approved.tsv" } | Copy-Item -Destination $dir
  Get-ChildItem -LiteralPath "$tree\data\solved_lighting" -Filter *.tsv -File -ErrorAction SilentlyContinue | Copy-Item -Destination $solved
  Copy-Item -LiteralPath "$tree\registry\level_roster.tsv" "$root\level_roster.tsv" -Force -ErrorAction SilentlyContinue
  Copy-Item -LiteralPath "$tree\data\bake_calibration.tsv" "$root\data\bake_calibration.tsv" -Force -ErrorAction SilentlyContinue
  $header = @{}
  foreach ($line in @(Get-Content -LiteralPath "$dir\fits.tsv" -ErrorAction SilentlyContinue)) {
    if ($line -cmatch '^#([a-z_]+)\t(.*)$') { $header[$Matches[1]] = $Matches[2] }
  }
  Set-FakeMarkers $root @("`0ECHOFITKEY1 scheme=$($header["key_scheme"]) fit_method=$($header["fit_method"]) baker=$($header["baker"]) fit_code=$($header["fit_code"]);`0")
  Clear-InternalNotes $root
}

# A solver table as the solver writes it, holding a stock value so only the allow-list lets it pass.
function New-SolverTable([string]$file) {
  New-Item -ItemType Directory -Force -Path (Split-Path -Parent $file) | Out-Null
  $v = (& python -I (Join-Path $PSScriptRoot "check_game_tables.py") --value-needle)
  [IO.File]::WriteAllText($file, "solved_lighting`t1`nlevel`tmpl_arena_a`nlight`t$($v -replace ' ', "`t")`n")
}

# The selftest's build: fake tools that check how they are called and answer as the arm says, beside a copy of the
# fake package's EchoConstruct.exe.
$fakeBuild = Join-Path ([IO.Path]::GetTempPath()) ("ec_pkgbuild_" + [guid]::NewGuid().ToString("N"))
$fakeFitToolBody = {
  param($exe, $arguments)
  $name = Split-Path -Leaf $exe
  $dir = $arguments[-1]
  $want = if ($name -eq "bake_calib_tests.exe") { "--check-approvals|$dir" } else { "--gather-digest|$Corpus|--shipped|$dir" }
  if (($arguments -join "|") -cne $want -or $dir -notlike "*\EchoConstruct\$fitsDir") {
    return @{ Rc = 1; Lines = @("FAIL fake tool: $name called with $($arguments -join ' ')") }
  }
  switch ("$name $script:fitToolArm") {
    "bake_calib_tests.exe approvals refuse" { return @{ Rc = 1; Lines = @("FAIL fits: unsolved_approved.tsv's column line is not level, law_key, approved_on, reason") } }
    "lighting_ship_tooling_tests.exe digest changed" {
      return @{ Rc = 1; Lines = @("FAIL gather_digest: mpl_fixture_a: lighting inputs changed", "FAIL gather_digest: 3 fitted levels checked, 1 changed, 0.10 s (0.03 s per level)") } }
    "lighting_ship_tooling_tests.exe tool died" { return @{ Rc = -1073741819; Lines = @("loading corpus") } }
  }
  return @{ Rc = 0; Lines = @("PASS") }
}

function Set-FakeBuild([string]$root, [string]$mode) {
  $script:fakeFitTool = $fakeFitToolBody
  $script:fitToolArm = $mode
  $script:Corpus = "fake-corpus"
  $script:BuildDir = if ($mode -eq "no build") { "" } else { $fakeBuild }
  New-Item -ItemType Directory -Force -Path $fakeBuild | Out-Null
  foreach ($tool in @("bake_calib_tests.exe", "lighting_ship_tooling_tests.exe")) { [IO.File]::WriteAllText("$fakeBuild\$tool", "fake") }
  if ($mode -eq "tool missing") { Remove-Item -LiteralPath "$fakeBuild\lighting_ship_tooling_tests.exe" }
  if (Test-Path -LiteralPath "$root\EchoConstruct.exe") { Copy-Item -LiteralPath "$root\EchoConstruct.exe" "$fakeBuild\EchoConstruct.exe" -Force }
  if ($mode -eq "other build") { [IO.File]::AppendAllText("$fakeBuild\EchoConstruct.exe", "rebuilt") }
}

function Invoke-SelfTest {
  $scratch = Join-Path ([IO.Path]::GetTempPath()) ("ec_pkgself_" + [guid]::NewGuid().ToString("N"))
  # A made-up target in place of the packaging user's own: the bucket is "maps" with no prefix (audit F3).
  $script:publishTarget = @{ Accounts = @("7f3a9c2e5b8d1046a2c4e6f8091b3d5c"); Hosts = @("cdn.example-maps.net"); Buckets = @(@{ Name = "maps"; Prefix = "" }) }
  $mapsWords = "maps`0maps/maps`0/maps/`0v1/maps/manifest.signed`0v1/maps/manifests/`0https://<account>.r2.cloudflarestorage.com`0.r2.cloudflarestorage.com`0"
  $fx = $fitFixture
  $relA = "$fitsDir\$($fx.File["mpl_fixture_a"])"
  $extraFit = "mpl_fixture_a-{0}-m{1}-{2}.lighting" -f (Get-TextSha256 "another lightmap").Substring(0, 32), $fx.FitMethod, $fx.LawKey.Substring(0, 16)
  $otherCode = Get-TextSha256 "another fit code"
  $arms = [ordered]@{
    "clean"             = @{ Expect = $null;                   Mutate = {} }
    "fits: the tree's shipped fits" = @{ Expect = $null; Mutate = { param($r) Use-TreeFits $r } }
    "planted game file" = @{ Expect = "FAIL game-derived: data\scripts\home_pairs.tsv"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\data\scripts\home_pairs.tsv", "asset`tx`ty`tz`n") } }
    "crt removed"       = @{ Expect = "FAIL dependency: EchoConstruct.exe imports vcruntime140.dll"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\vcruntime140.dll" } }
    "test binary"       = @{ Expect = "FAIL test binary: inspect_tests.exe"
                             Mutate = { param($r) New-FakePe "$r\inspect_tests.exe" @("kernel32.dll") } }
    "dbgcore in loader" = @{ Expect = "FAIL echoloader binary: loader\dbgcore.dll"
                             Mutate = { param($r) New-FakePe "$r\loader\dbgcore.dll" @("kernel32.dll") } }
    "dbgcore beside exe"= @{ Expect = "FAIL echoloader binary: dbgcore.dll"
                             Mutate = { param($r) New-FakePe "$r\dbgcore.dll" @("kernel32.dll") } }
    "plugin shutdown"   = @{ Expect = "FAIL plugin export: loader\EchoMapLoader.dll exports NevrPluginShutdown"
                             Mutate = { param($r) New-FakePe "$r\loader\EchoMapLoader.dll" @("kernel32.dll") ($pluginExports + "NevrPluginShutdown") } }
    "plugin no initex"  = @{ Expect = "FAIL plugin export: loader\EchoMapLoader.dll does not export NevrPluginInitEx"
                             Mutate = { param($r) New-FakePe "$r\loader\EchoMapLoader.dll" @("kernel32.dll") @($pluginExports | Where-Object { $_ -ne "NevrPluginInitEx" }) } }
    "plugin lower case" = @{ Expect = "FAIL plugin export: loader\EchoMapLoader.dll does not export NevrPluginGetInfo"
                             Mutate = { param($r) New-FakePe "$r\loader\EchoMapLoader.dll" @("kernel32.dll") @($pluginExports | ForEach-Object { $_.ToLowerInvariant() }) } }
    "no EvrMapLoader"   = @{ Expect = "FAIL missing: loader\EvrMapLoader.dll"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\loader\EvrMapLoader.dll" } }
    "no test start"     = @{ Expect = "FAIL missing: EchoConstructTestStart.dll"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\EchoConstructTestStart.dll" } }
    "nevr_setup back"   = @{ Expect = "FAIL no longer shipped: nevr_setup.exe"
                             Mutate = { param($r) New-FakePe "$r\nevr_setup.exe" @("kernel32.dll", "vcruntime140.dll") } }
    "fragment deleted"  = @{ Expect = "FAIL ui fragments: ui\finding_text.d\ndk.tsv missing"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\ui\finding_text.d\ndk.tsv" } }
    "fragments absent"  = @{ Expect = @("FAIL ui fragments: ui\ui_text.d\heal.tsv missing", "FAIL ui fragments: ui\finding_text.d\heal.tsv missing")
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\ui\ui_text.d", "$r\ui\finding_text.d" -Recurse } }
    "fragment changed"  = @{ Expect = "FAIL ui fragments: ui\ui_text.d\share.tsv differs from data\ui\ui_text.d\share.tsv"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\ui\ui_text.d\share.tsv", "extra.key`textra`n") } }
    "fragment stale"    = @{ Expect = "FAIL ui fragments: ui\ui_text.d\removed.tsv is not in data\ui"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\ui\ui_text.d\removed.tsv", "old.key`told`n") } }
    "no finding text"   = @{ Expect = "FAIL missing: ui\finding_text.tsv"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\ui\finding_text.tsv" } }
    "no releases url"   = @{ Expect = "FAIL ui text: ui\ui_text.tsv does not parse: it has no url.nevr_releases row"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\ui\ui_text.tsv", "# key`ttext`nurl.echoloader`thttps://example.org/loader`n") } }
    "planted drive path"= @{ Expect = "FAIL machine string in EchoConstruct.exe: 'D:\Work\MapEditor\"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\EchoConstruct.exe", "`0D:\Work\MapEditor\data`0", [Text.Encoding]::Unicode) } }
    "planted profile"   = @{ Expect = "FAIL machine string in script_check.exe: '\Users\"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\script_check.exe", "`0%s\Users\someone\x`0", [Text.Encoding]::ASCII) } }
    "notice lacks one"  = @{ Expect = "FAIL notices: THIRD_PARTY_NOTICES.txt lacks the text of licenses\other\LICENSE"
                             Mutate = { param($r) New-Item -ItemType Directory -Force -Path "$r\licenses\other" | Out-Null
                                        [IO.File]::WriteAllText("$r\licenses\other\LICENSE", "Other licence`n") } }
    "notice shares text" = @{ Expect = "FAIL notices: THIRD_PARTY_NOTICES.txt has no section for licenses\twin\LICENSE"
                             Mutate = { param($r) New-Item -ItemType Directory -Force -Path "$r\licenses\twin" | Out-Null
                                        [IO.File]::WriteAllText("$r\licenses\twin\LICENSE", "Lib licence text`n") } }
    "one-letter folder" = @{ Expect = "FAIL machine path in script\catalog\c.tsv: 'D:/b/notes.md"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\script\catalog\c.tsv", "## see D:/b/notes.md`n") } }
    "internal: address"= @{ Expect = "FAIL internal: script/scripts/s.tsv names a place in the game's program (1x)"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\script\scripts\s.tsv", "Node`tsub_" + "14127ED30`n") } }
    "internal: address in a program"= @{ Expect = "FAIL internal: loader/EchoMapLoader.dll names a place in the game's program (1x)"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\loader\EchoMapLoader.dll", "`0memory use @0x" + "14154865C`0", [Text.Encoding]::ASCII) } }
    "internal: machine code"= @{ Expect = "FAIL internal: data/modes/m.tsv names a note about the game's machine code (1x)"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\data\modes\m.tsv", "arena`tread from the decompiled setup`n") } }
    "internal: report"= @{ Expect = "FAIL internal: data/modes/m.tsv names our own reports or work packages (1x)"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\data\modes\m.tsv", "arena`tsee orch/reports/X`n") } }
    "internal: agent"= @{ Expect = "FAIL internal: README.md names an agent's name (1x)"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\README.md", "Found by eng-fixes2`n") } }
    "internal: comment"= @{ Expect = "FAIL internal: data/modes/m.tsv holds 1 comment lines"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\data\modes\m.tsv", "# rows from the last census`n") } }
    "internal: tool table"= @{ Expect = "FAIL internal: script/catalog/SLOT_FUNCTIONS.tsv is a table of our tools"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\script\catalog\SLOT_FUNCTIONS.tsv", "slot`tname`n") } }
    "unlisted link"     = @{ Expect = "FAIL privacy: README.md:2  url-host"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\README.md", "https:" + "//unlisted.invalid-host.net/page`n") } }
    "notices missing"   = @{ Expect = "FAIL missing: THIRD_PARTY_NOTICES.txt"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\THIRD_PARTY_NOTICES.txt" } }
    "echoloader binary" = @{ Expect = "FAIL echoloader binary: EchoLoader.dll"
                             Mutate = { param($r) New-FakePe "$r\EchoLoader.dll" @("kernel32.dll") } }
    "planted table id"  = @{ Expect = "FAIL game table value in mod_load.exe"
                             Mutate = { param($r) $id = [Convert]::ToUInt64((& python -I (Join-Path $PSScriptRoot "check_game_tables.py") --needle), 16)
                                        $bytes = [BitConverter]::GetBytes($id)
                                        $f = [IO.File]::Open("$r\mod_load.exe", "Append"); $f.Write($bytes, 0, 8); $f.Close() } }
    "font removed"      = @{ Expect = "FAIL missing: ui\lucide.ttf"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\ui\lucide.ttf" } }
    "font corrupt"      = @{ Expect = "FAIL font: ui\Inter-Regular.ttf does not load"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\ui\Inter-Regular.ttf", "not a font") } }
    "ui text broken"    = @{ Expect = "FAIL ui text: ui\ui_text.tsv does not parse"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\ui\ui_text.tsv", "tooltip.only`n") } }
    "py forward path"   = @{ Expect = "FAIL machine path in script\catalog\schema.py: 'D:/Work/SomeMaps/"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\script\catalog\schema.py", "sys.path.insert(0, r'D:/Work/SomeMaps/source')`n") } }
    "tsv profile path"  = @{ Expect = "FAIL machine path in data\ui\kiosk_wiring.tsv: '\Users\"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\data\ui\kiosk_wiring.tsv", "log`t%s\Users\someone\x`n") } }
    "written coordinate" = @{ Expect = "FAIL game table value in data\kits\frames.tsv: coordinate (2.5,0.13,-17.42)"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\data\kits\frames.tsv", "x`tgoal actor world position (2.5,0.13,-17.42)`n") } }
    "generated kit"     = @{ Expect = "FAIL game-derived: data\kits\arena_match.tsv is a kit"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\data\kits\arena_match.tsv", "kit`tarena_match`n") } }
    "generated template"= @{ Expect = "FAIL game-derived: templates\blank_arena.tsv is a map template"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\templates\blank_arena.tsv", "# EditorMk2 map template.`nkey`tblank_arena`n") } }
    "shipped solver table" = @{ Expect = $null
                             Mutate = { param($r) New-SolverTable "$r\bake\solved_lighting\mpl_arena_a.tsv" } }
    "unlisted solver table" = @{ Expect = "FAIL game-derived: bake\solved_lighting\mpl_unlisted.tsv is a light-solver table"
                             Mutate = { param($r) New-SolverTable "$r\bake\solved_lighting\mpl_unlisted.tsv" } }
    "solver table elsewhere" = @{ Expect = "FAIL game table value in data\mpl_arena_a.tsv"
                             Mutate = { param($r) New-SolverTable "$r\data\mpl_arena_a.tsv" } }
    "shipped table, machine path" = @{ Expect = "FAIL machine path in bake\solved_lighting\mpl_arena_a.tsv"
                             Mutate = { param($r) New-SolverTable "$r\bake\solved_lighting\mpl_arena_a.tsv"
                                        [IO.File]::AppendAllText("$r\bake\solved_lighting\mpl_arena_a.tsv", "log`t%s\Users\someone\x`n") } }
    "stock value"       = @{ Expect = "FAIL game table value in data\kits\frames.tsv"
                             Mutate = { param($r) $v = (& python -I (Join-Path $PSScriptRoot "check_game_tables.py") --value-needle)
                                        [IO.File]::AppendAllText("$r\data\kits\frames.tsv", "offset`t$($v -replace ' ', "`t")`n") } }
    "r2 endpoint in exe" = @{ Expect = "FAIL publish target string '9a8b7c6d5e4f30211203f4e5d6c7b8a9.r2.cloudflarestorage.com' in EchoConstruct.exe"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\EchoConstruct.exe", "`0https://9a8b7c6d5e4f30211203f4e5d6c7b8a9.r2.cloudflarestorage.com`0", [Text.Encoding]::ASCII) } }
    "r2.dev in utf-16 data" = @{ Expect = "FAIL publish target string 'pub-0a1b2c3d4e5f60718293a4b5c6d7e8f9.r2.dev' in data\target.dat"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\data\target.dat", "base https://pub-0a1b2c3d4e5f60718293a4b5c6d7e8f9.r2.dev/", [Text.Encoding]::Unicode) } }
    "account id in exe" = @{ Expect = "FAIL publish target string '7f3a9c2e5b8d1046a2c4e6f8091b3d5c' in EchoConstruct.exe"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\EchoConstruct.exe", "`07f3a9c2e5b8d1046a2c4e6f8091b3d5c`0", [Text.Encoding]::ASCII) } }
    "bucket url in exe" = @{ Expect = "FAIL publish target string '.r2.cloudflarestorage.com/maps/' in EchoConstruct.exe"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\EchoConstruct.exe", "`0https://x.r2.cloudflarestorage.com/maps/`0", [Text.Encoding]::ASCII) } }
    "public host in exe" = @{ Expect = "FAIL publish target string 'cdn.example-maps.net' in script_check.exe"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\script_check.exe", "`0https://cdn.example-maps.net/v1/`0", [Text.Encoding]::Unicode) } }
    "bucket maps, clean" = @{ Expect = $null
                             Mutate = { param($r) foreach ($encoding in [Text.Encoding]::ASCII, [Text.Encoding]::Unicode) {
                                          [IO.File]::AppendAllText("$r\EchoConstruct.exe", $mapsWords * 20, $encoding) } } }
    "zip of clean"      = @{ Expect = $null;                   Mutate = {}; Zip = "/" }
    "zip backslashes"   = @{ Expect = "FAIL zip entry separator:"; Mutate = {}; Zip = "\" }
    "fits: approved unsolved" = @{ Expect = $null; Note = "APPROVED fits: mpl_fixture_c ships unsolved (fixture approval)"
                             Mutate = { param($r) Set-FakeUnsolved $r "mpl_fixture_c"; Add-FakeApproval $r "mpl_fixture_c" $fx.LawKey } }
    "fits: stale-key file" = @{ Expect = "FAIL fits: $relA was fitted under another law key"
                             Mutate = { param($r) $f = "$r\$relA"; [IO.File]::WriteAllText($f, [IO.File]::ReadAllText($f).Replace("law_sha256=$($fx.LawKey)", "law_sha256=$(Get-TextSha256 'older law key')")) } }
    "fits: fitted file missing" = @{ Expect = "FAIL fits: mpl_fixture_a's fit $relA is missing"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\$relA" } }
    "fits: extra .lighting" = @{ Expect = "FAIL fits: $fitsDir\$extraFit is not a fit fits.tsv lists"
                             Mutate = { param($r) Copy-Item -LiteralPath "$r\$relA" "$r\$fitsDir\$extraFit" } }
    "fits: .lighting elsewhere" = @{ Expect = "FAIL fits: data\stray.lighting is a lighting fit outside $fitsDir"
                             Mutate = { param($r) Copy-Item -LiteralPath "$r\$relA" "$r\data\stray.lighting" } }
    "fits: law row changed" = @{ Expect = "FAIL fits: the '*' row of data\bake_calibration.tsv is not the one the fits were solved under"
                             Mutate = { param($r) [IO.File]::WriteAllText("$r\data\bake_calibration.tsv", "$($fx.LawRow);bounces=4`n") } }
    "fits: roster level absent" = @{ Expect = "FAIL fits: mpl_fixture_e is in level_roster.tsv but not in fits.tsv"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\level_roster.tsv", "0x00000000000000AC`tmpl_fixture_e`t`t`tKNOWN`tTrue`n") } }
    "fits: baker differs" = @{ Expect = "FAIL fits: solved with light baker 22, this EchoConstruct.exe is light baker 23"
                             Mutate = { param($r) Set-FakeMarkers $r @(Get-FakeMarker $fx.FitMethod "23" $fx.FitCode) } }
    "fits: fit method differs" = @{ Expect = "FAIL fits: solved with fit method 7, this EchoConstruct.exe is fit method 8"
                             Mutate = { param($r) Set-FakeMarkers $r @(Get-FakeMarker "8" $fx.Baker $fx.FitCode) } }
    "fits: fit code differs" = @{ Expect = "FAIL fits: the shipped lighting was solved by fit code $($fx.FitCode), this EchoConstruct.exe was built from fit code $otherCode"
                             Mutate = { param($r) Set-FakeMarkers $r @(Get-FakeMarker $fx.FitMethod $fx.Baker $otherCode) } }
    "fits: marker missing" = @{ Expect = "FAIL fits: EchoConstruct.exe carries no fit key marker"
                             Mutate = { param($r) Set-FakeMarkers $r @() } }
    "fits: two markers"   = @{ Expect = "FAIL fits: EchoConstruct.exe carries 2 fit key markers, not one"
                             Mutate = { param($r) $m = Get-FakeMarker $fx.FitMethod $fx.Baker $fx.FitCode; Set-FakeMarkers $r @($m, $m) } }
    "fits: manifest missing" = @{ Expect = "FAIL fits: $fitsDir\fits.tsv missing"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\$fitsDir\fits.tsv" } }
    "fits: zero fitted"   = @{ Expect = "FAIL fits: 0 fitted levels"
                             Mutate = { param($r) foreach ($level in "mpl_fixture_a", "mpl_fixture_b") {
                                          Remove-Item -LiteralPath "$r\$fitsDir\$($fx.File[$level])"
                                          Set-FakeFitRow $r $level @{ outcome = "refused"; file = "-"; attempts = "2"; code = "BAKE.LIGHTING.UNUSABLE_STOCK" } } } }
    "fits: 0 of 0"        = @{ Expect = @("FAIL fits: level_roster.tsv lists no level", "FAIL fits: 0 fitted levels", "FAIL fits: no level in fits.tsv has a stock lightmap")
                             Mutate = { param($r) Get-ChildItem -LiteralPath "$r\$fitsDir" -Filter *.lighting | Remove-Item
                                        [IO.File]::WriteAllText("$r\level_roster.tsv", "# self_hash`tname`n")
                                        $f = "$r\$fitsDir\fits.tsv"; [IO.File]::WriteAllText($f, ((Get-Content -LiteralPath $f | Where-Object { $_.StartsWith("#") -or $_.StartsWith("level`t") }) -join "`n") + "`n") } }
    "fits: non-deterministic refusal" = @{ Expect = "FAIL fits: mpl_fixture_c refused with BAKE.LIGHTING.DERIVE, which is not a deterministic refusal"
                             Mutate = { param($r) Set-FakeFitRow $r "mpl_fixture_c" @{ code = "BAKE.LIGHTING.DERIVE" } } }
    "fits: refusal not reproduced" = @{ Expect = "FAIL fits: mpl_fixture_c refused after 1 attempt(s)"
                             Mutate = { param($r) Set-FakeFitRow $r "mpl_fixture_c" @{ attempts = "1" } } }
    "fits: unapproved unsolved" = @{ Expect = "FAIL fits: mpl_fixture_c is unsolved and not approved"
                             Mutate = { param($r) Set-FakeUnsolved $r "mpl_fixture_c" } }
    "fits: approval under another key" = @{ Expect = "FAIL fits: approval for mpl_fixture_c was given under another law key"
                             Mutate = { param($r) Set-FakeUnsolved $r "mpl_fixture_c"; Add-FakeApproval $r "mpl_fixture_c" (Get-TextSha256 "older law key") } }
    "fits: solved row's file missing" = @{ Expect = "FAIL fits: mpl_arena_a is solved by bake\solved_lighting\mpl_arena_a.tsv, which is not in the package"
                             Mutate = { param($r) Remove-Item -LiteralPath "$r\bake\solved_lighting\mpl_arena_a.tsv" } }
    "fits: approval for a fitted level" = @{ Expect = "FAIL fits: mpl_fixture_a is approved to ship unsolved, but fits.tsv says fitted"
                             Mutate = { param($r) Add-FakeApproval $r "mpl_fixture_a" $fx.LawKey } }
    "fits: two levels on one file" = @{ Expect = "FAIL fits: mpl_fixture_b's fit is named $($fx.File["mpl_fixture_a"]);"
                             Mutate = { param($r) Set-FakeFitRow $r "mpl_fixture_b" @{ file = $fitFixture.File["mpl_fixture_a"] } } }
    "fits: misnamed file" = @{ Expect = "FAIL fits: mpl_fixture_a's fit is named mpl_fixture_a.lighting"
                             Mutate = { param($r) Rename-Item -LiteralPath "$r\$relA" "mpl_fixture_a.lighting"; Set-FakeFitRow $r "mpl_fixture_a" @{ file = "mpl_fixture_a.lighting" } } }
    "fits: unknown field in a fit" = @{ Expect = "FAIL fits: $relA has a line a lighting fit does not carry: 'source_file=mpl_fixture_a.kfclvl'"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\$relA", "`nsource_file=mpl_fixture_a.kfclvl") } }
    "fits: fit lacks its gather digest" = @{ Expect = "FAIL fits: $relA has no gather_digest field"
                             Mutate = { param($r) $f = "$r\$relA"; [IO.File]::WriteAllText($f, (([IO.File]::ReadAllLines($f) | Where-Object { -not $_.StartsWith("gather_digest=") }) -join "`n")) } }
    "fits: gather digest not its row's" = @{ Expect = "FAIL fits: $relA's gather digest is not the one mpl_fixture_a's fits.tsv row records"
                             Mutate = { param($r) Set-FakeFitRow $r "mpl_fixture_a" @{ gather_digest = (Get-TextSha256 "another gather") } } }
    "fits: row records no gather digest" = @{ Expect = "FAIL fits: mpl_fixture_a is fitted but its fits.tsv row records no gather digest"
                             Mutate = { param($r) Set-FakeFitRow $r "mpl_fixture_a" @{ gather_digest = "-" } } }
    "fits: malformed manifest row" = @{ Expect = "FAIL fits: fits.tsv line 14 has 2 fields, its column line has 10"
                             Mutate = { param($r) [IO.File]::AppendAllText("$r\$fitsDir\fits.tsv", "mpl_fixture_e`tfitted`n") } }
    "fits: stock value in a fit" = @{ Expect = "FAIL game table value in $relA"
                             Mutate = { param($r) $v = (& python -I (Join-Path $PSScriptRoot "check_game_tables.py") --value-needle)
                                        [IO.File]::AppendAllText("$r\$relA", ";ambient_radiance=$($v -replace ' ', ',')") } }
    "fits: no build given" = @{ Expect = "FAIL fits: the approvals and gather digests were not checked"; Tools = "no build"; Mutate = {} }
    "fits: exe from another build" = @{ Expect = "FAIL fits: EchoConstruct.exe is not the one in -BuildDir"; Tools = "other build"; Mutate = {} }
    "fits: build lacks a tool" = @{ Expect = "FAIL fits: -BuildDir $fakeBuild has no lighting_ship_tooling_tests.exe"; Tools = "tool missing"; Mutate = {} }
    "fits: approval reader refuses" = @{ Expect = "FAIL fits: unsolved_approved.tsv's column line is not level, law_key, approved_on, reason"
                             Tools = "approvals refuse"; Mutate = {} }
    "fits: gather digest changed" = @{ Expect = "FAIL gather_digest: mpl_fixture_a: lighting inputs changed"; Tools = "digest changed"; Mutate = {} }
    "fits: digest tool died" = @{ Expect = "FAIL fits: lighting_ship_tooling_tests.exe exited -1073741819: loading corpus"; Tools = "tool died"; Mutate = {} }
  }
  $bad = 0
  try {
    foreach ($name in @($arms.Keys | Where-Object { $_ -like $Arm })) {
      $case = $arms[$name]
      $folder = $name -replace '[^A-Za-z0-9.-]', '_'
      $root = Join-Path $scratch $folder | Join-Path -ChildPath "EchoConstruct"
      New-FakePackage $root
      & $case.Mutate $root
      Write-PackageManifest $root "0.0.0"   # a packager that shipped the mutant would list it too
      Set-FakeBuild $root $case.Tools
      $target = $root
      if ($case.Zip) {
        $target = Join-Path $scratch ($folder + ".zip")
        Write-PackageZip $root $target $case.Zip
      }
      $failures = @(Test-Package $target)
      if ($null -eq $case.Expect) { $ok = $failures.Count -eq 0 }
      else { $ok = @(@($case.Expect) | Where-Object { $want = $_; -not @($failures | Where-Object { $_.StartsWith($want) }).Count }).Count -eq 0 }
      if ($case.Note -and $fitNotes -cnotcontains $case.Note) { $ok = $false; $failures += "(no '$($case.Note)' line)" }
      $verdict = if ($ok) { "ok" } else { $bad++; "WRONG" }
      Write-Output ("{0,-5} {1}: {2}" -f $verdict, $name, $(if ($failures.Count) { $failures -join " | " } else { "passes" }))
    }
  } finally {
    Remove-Item -LiteralPath $scratch, $fakeBuild -Recurse -Force -ErrorAction SilentlyContinue
  }
  if ($bad) { Write-Output "PACKAGE CHECK SELFTEST FAIL ($bad arm(s) wrong)"; exit 1 }
  Write-Output "PACKAGE CHECK SELFTEST PASS"
}

if ($SelfTest) { $fitFixture = New-FitFixture }
if ($SelfTest -and $Plant) {
  $root = Join-Path ([IO.Path]::GetTempPath()) ("ec_pkgplant_" + [guid]::NewGuid().ToString("N")) | Join-Path -ChildPath "EchoConstruct"
  New-FakePackage $root
  [IO.File]::WriteAllText("$root\data\scripts\home_pairs.tsv", "asset`tx`ty`tz`n")
  Write-PackageManifest $root "0.0.0"
  Set-FakeBuild $root ""
  $Path = $root
} elseif ($SelfTest) {
  Invoke-SelfTest
  exit 0
}
if (-not $Path) { Write-Output "usage: check_package.ps1 -Path <zip|folder> | -SelfTest [-Plant]"; exit 2 }
if ($WriteManifest) { Write-PackageManifest $Path $Version; exit 0 }
if ($WriteZip) { Write-PackageZip $Path $WriteZip; exit 0 }

$failures = @(Test-Package $Path)
if ($SelfTest) { Remove-Item -LiteralPath (Split-Path -Parent $Path), $fakeBuild -Recurse -Force -ErrorAction SilentlyContinue }
$fitNotes | ForEach-Object { Write-Output $_ }
$failures | ForEach-Object { Write-Output $_ }
if ($failures.Count) { Write-Output "PACKAGE CHECK FAIL ($($failures.Count))"; exit 1 }
Write-Output "PACKAGE CHECK PASS"

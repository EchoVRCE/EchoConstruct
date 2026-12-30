# ─────────────────────────────────────────────────────────────────────────────
#  gate: contracts-compile        lane: fast        blocking: yes
#  The Wave-0 exit oracle for `14` — the falsifiable form of "the contracts are frozen".
#
#  WHAT CHANGED AFTER FINAL_A (attacks 6b/6c/7d), and why each change is load-bearing:
#
#  1. THE CONTROLS ARE NOW ARTIFACT-COUPLED. The previous control declared its own incomplete type
#     inside the control file and therefore fired against an EMPTY echo_contracts.hpp — it proved a
#     property of the C++ standard library, not of the artifact. Every control here is an ANCHORED
#     MUTATION of the frozen artifact itself: if the anchor string is not present in the artifact the
#     gate FAILS ("anchor missing"), it does not report a fired control. An empty header cannot pass.
#
#  2. ONE CONTROL PER DECLARED VIOLATION CLASS (13 §5.1), all four, all must fire. The previous gate
#     declared three classes and injected one, and passed a header containing all three defects —
#     including a re-introduced Result<void>, the exact C-1 defect `14` §0 exists to close.
#
#  3. INSTANTIATION COVERAGE IS CHECKED. A compile gate only covers what its TU instantiates;
#     declarations of ill-formed specialisations are legal C++ until instantiated. So every
#     namespace-scope type defined in the header must be named by check_instantiate.cpp, and the
#     `uninstantiated-type` control proves that check bites. Coverage can no longer freeze at
#     whatever the TU happened to mention on the day it was written.
#
#  4. THE PRODUCT COMPILER IS PRIMARY. The product is D3D12 + DXC and `06` §5 pins an MSVC codegen
#     backend, so MSVC is the toolchain the frozen contracts will actually be consumed by; g++ is a
#     secondary portability check. A missing toolchain is NOT-RUN for that arm (13 §1.2), never PASS,
#     and MSVC NOT-RUN makes the whole gate NOT-RUN.
#
#  5. NOTHING IS WRITTEN INTO THE SOURCE TREE. All objects, executables and mutated copies live under
#     -WorkDir (default: the system temp). `repro-build` forbids a gate dirtying the tree it checks,
#     and the previous run left a 2.1 MB contracts_smoke.exe in design/contracts/.
# ─────────────────────────────────────────────────────────────────────────────
[CmdletBinding()]
param(
  [string] $Gxx     = "C:\msys64\ucrt64\bin\g++.exe",
  [string] $VcVars  = "",
  [string] $WorkDir = (Join-Path ([System.IO.Path]::GetTempPath()) ("contracts-gate-" + [guid]::NewGuid().ToString("N")))
)

$ErrorActionPreference = "Stop"
$script:sw = [System.Diagnostics.Stopwatch]::StartNew()
$src = $PSScriptRoot
# -WorkDir is deleted at the end, so it must be this gate's own folder: absent, empty, or marked by an earlier run.
$workMarker = Join-Path $WorkDir '.echo_test_scratch'
if ((Test-Path -LiteralPath $WorkDir) -and -not (Test-Path -LiteralPath $workMarker) -and (Get-ChildItem -LiteralPath $WorkDir -Force | Select-Object -First 1)) {
  Write-Host "REFUSED -WorkDir $WorkDir holds files this gate did not make (no .echo_test_scratch); nothing was deleted"
  exit 2
}
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
Set-Content -LiteralPath $workMarker -Value 'test scratch: a test may empty this folder'

$HEADER = Join-Path $src "echo_contracts.hpp"
$INST   = Join-Path $src "check_instantiate.cpp"
$LINK   = Join-Path $src "check_link.cpp"

$script:fail = @()
$script:notrun = @()
function Fail($m) { $script:fail += $m; Write-Host "  FAIL  $m" }
function Note($m) { Write-Host "  ..    $m" }

# ── toolchains ───────────────────────────────────────────────────────────────
if (-not $VcVars) { $VcVars = "$(& (Join-Path $PSScriptRoot '..\..\tools\find_vcvars.ps1'))" }
$haveMsvc = [bool]$VcVars -and (Test-Path $VcVars)
$haveGxx  = Test-Path $Gxx
if (-not $haveMsvc) { $script:notrun += "msvc (vcvars64.bat not found at '$VcVars')" }
if (-not $haveGxx)  { $script:notrun += "g++ (not found at '$Gxx')" }

function Build-Msvc([string]$dir, [string]$hdrDir, [string]$inst, [string]$link, [string]$exe) {
  $bat = Join-Path $dir "b.bat"
  @(
    '@echo off',
    "call `"$VcVars`" >nul",
    "cl /nologo /std:c++20 /W4 /WX /EHsc /permissive- /I`"$hdrDir`" /Fe:`"$exe`" /Fo:`"$dir\\`" `"$inst`" `"$link`""
  ) | Out-File -Encoding ascii $bat
  $null = & cmd /c "`"$bat`" 2>&1"
  return $LASTEXITCODE
}
function Build-Gxx([string]$hdrDir, [string]$inst, [string]$link, [string]$exe) {
  $null = & cmd /c "`"$Gxx`" -std=c++20 -Wall -Wextra -Werror -I`"$hdrDir`" -o `"$exe`" `"$inst`" `"$link`" 2>&1"
  return $LASTEXITCODE
}

# ── 1. baseline: the frozen artifact compiles, links and smokes, on both toolchains ──────────────
$base = Join-Path $WorkDir "base"; New-Item -ItemType Directory -Force -Path $base | Out-Null
Copy-Item $HEADER, $INST, $LINK $base

if ($haveMsvc) {
  Note "MSVC baseline (product toolchain)"
  $exe = Join-Path $base "smoke_msvc.exe"
  if ((Build-Msvc $base $base (Join-Path $base "check_instantiate.cpp") (Join-Path $base "check_link.cpp") $exe) -ne 0) {
    Fail "MSVC: frozen contracts do not compile+link"
  } else {
    & $exe | Out-Null
    if ($LASTEXITCODE -ne 0) { Fail "MSVC: smoke binary returned $LASTEXITCODE" }
  }
}
if ($haveGxx) {
  Note "g++ baseline (portability arm)"
  $exe = Join-Path $base "smoke_gxx.exe"
  if ((Build-Gxx $base (Join-Path $base "check_instantiate.cpp") (Join-Path $base "check_link.cpp") $exe) -ne 0) {
    Fail "g++: frozen contracts do not compile+link"
  } else {
    & $exe | Out-Null
    if ($LASTEXITCODE -ne 0) { Fail "g++: smoke binary returned $LASTEXITCODE" }
  }
}

# ── 2. instantiation coverage: every namespace-scope type must be named by the instantiation TU ───
$hdrText  = Get-Content $HEADER -Raw -ErrorAction SilentlyContinue
if ([string]::IsNullOrEmpty($hdrText)) {
  # minor-1: an empty/unreadable artifact must still reach the verdict block. Previously
  # $ErrorActionPreference="Stop" aborted on the first regex against a null, so a runner parsing
  # stdout for the gate tag saw nothing at all on the very input the gate exists to reject.
  Fail "the frozen contract is empty or unreadable - coverage and hygiene cannot be evaluated"
  $hdrText = ""
}
$instTextRaw = Get-Content $INST -Raw
# MAJOR-6: strip comments before the coverage scan. `// SneakyType -- TODO: instantiate later` used
# to satisfy the check, and the PASS line then said "N types instantiated" untruthfully.
# Get-DeclaredFreeFunctions already did this for hygiene; coverage did not.
$instText = [regex]::Replace([regex]::Replace($instTextRaw, '/\*[\s\S]*?\*/', ''), '//[^
]*', '')
$defined  = [System.Collections.Generic.List[string]]::new()
foreach ($m in [regex]::Matches($hdrText, '(?m)^\s*(?:struct|class)\s+([A-Za-z_]\w*)\s*(?:final\s*)?(?:\:[^;{]*)?\{')) {
  $n = $m.Groups[1].Value
  if (-not $defined.Contains($n)) { $defined.Add($n) | Out-Null }
}
if ($defined.Count -lt 40) { Fail "coverage: only $($defined.Count) types parsed from the header - the parser or the artifact is wrong" }
$uncovered = @($defined | Where-Object { $instText -notmatch ('\b' + [regex]::Escape($_) + '\b') })
if ($uncovered.Count -gt 0) {
  Fail ("coverage: " + $uncovered.Count + " header type(s) never named by check_instantiate.cpp: " + ($uncovered -join ", "))
} else {
  Note "coverage: $($defined.Count)/$($defined.Count) header types named by the instantiation TU"
}

# ── 2b. DECLARATION HYGIENE — the hole FINAL_A attack 6c walked through ──────────────────────────
# A *declaration* of an ill-formed specialisation (`Result<void> f();`) or of a function over an
# incomplete type is legal C++ until instantiated, so a compile gate cannot see it. The fix is to
# make every namespace-scope free-function declaration in the frozen contract require a definition
# in check_link.cpp: defining it forces the instantiation the declaration deferred. A declaration
# nobody defines is therefore itself the defect, and it is detected textually.
function Get-DeclaredFreeFunctions([string]$text) {
  $noComments = [regex]::Replace($text, '//[^\r\n]*', '')
  $rx = '(?m)^(?<ret>[A-Za-z_][\w:<>,&\* ]*?)\s+(?<name>[A-Za-z_]\w*)\s*\([^;{)]*\)\s*(?:const\s*)?(?:noexcept\s*)?;\s*$'
  return @([regex]::Matches($noComments, $rx) | ForEach-Object { $_.Groups['name'].Value } | Sort-Object -Unique)
}
$linkText = Get-Content $LINK -Raw
$declared = Get-DeclaredFreeFunctions $hdrText
if ($declared.Count -lt 10) { Fail "declaration-hygiene: only $($declared.Count) free functions parsed - the parser or the artifact is wrong" }
$undefined = @($declared | Where-Object { $linkText -notmatch ('\b' + [regex]::Escape($_) + '\s*\(') })
if ($undefined.Count -gt 0) {
  Fail ("declaration-hygiene: declared but never defined in check_link.cpp: " + ($undefined -join ", "))
} else {
  Note "declaration-hygiene: $($declared.Count)/$($declared.Count) declared free functions are defined and thus instantiated"
}
# Comments are stripped first: `14` §0 and the header's own commentary NAME the C-1 defect in prose,
# and a scan that cannot tell code from the note explaining the fix is a scan that will be deleted.
$hdrCode = [regex]::Replace([regex]::Replace($hdrText, '/\*[\s\S]*?\*/', ''), '//[^\r\n]*', '')
if ($hdrCode -match 'Result\s*<\s*void\s*>') { Fail "declaration-hygiene: Result<void> is present in the frozen contract (the C-1 defect)" }

# ── 3. one must-fail control PER DECLARED VIOLATION CLASS, each anchored in the artifact ─────────
# gates.tsv declares: incomplete-type;unlinkable;result-void;uninstantiated-type;declared-not-defined
$controls = @(
  @{ name   = "incomplete-type"
     file   = "header"
     anchor = "struct Document {"
     repl   = "struct NeverDefinedContractType;`nstruct Document {`n    NeverDefinedContractType by_value_incomplete;"
     stage  = "compile" },

  @{ name   = "result-void"
     file   = "inst"
     anchor = "static Status status_path()"
     repl   = "static Result<void> reintroduced_c1_defect() { return Result<void>{}; }`nstatic void force_c1() { (void)reintroduced_c1_defect(); }`nstatic Status status_path()"
     stage  = "compile" },

  @{ name   = "unlinkable"
     file   = "link"
     anchor = "model::LevelToken IdentityFactory::mint(std::string_view) { return model::LevelToken{}; }"
     repl   = "// definition removed by the `unlinkable` control"
     stage  = "link" },

  @{ name   = "uninstantiated-type"
     file   = "header"
     anchor = "struct Document {"
     repl   = "struct ContractTypeNobodyInstantiates { int x{}; };`nstruct Document {"
     stage  = "coverage" },

  # FINAL_A attack 6c, verbatim: the exact C-1 defect re-introduced as a DECLARATION ONLY. The old
  # gate passed this. It must now fire in `hygiene`, not in `compile` — because a compiler cannot
  # see it, which is the whole point of the finding.
  @{ name   = "declared-not-defined"
     file   = "header"
     anchor = "Status write_package(const Package&, const std::filesystem::path&);"
     repl   = "Status write_package(const Package&, const std::filesystem::path&);`nResult<Package> reintroduced_c1_defect_decl_only();`nStatus takes_incomplete_decl_only(struct NeverDefinedContractTypeX);"
     stage  = "hygiene" }
)

foreach ($c in $controls) {
  $dir = Join-Path $WorkDir ("ctl-" + $c.name); New-Item -ItemType Directory -Force -Path $dir | Out-Null
  Copy-Item $HEADER, $INST, $LINK $dir
  $target = switch ($c.file) { "header" { Join-Path $dir "echo_contracts.hpp" }
                               "inst"   { Join-Path $dir "check_instantiate.cpp" }
                               "link"   { Join-Path $dir "check_link.cpp" } }
  $txt = Get-Content $target -Raw
  # ARTIFACT COUPLING: the anchor must exist in the real artifact. If it does not, the artifact is
  # not the thing this gate claims to test, and the gate FAILS rather than reporting a fired control.
  if ($txt -notmatch [regex]::Escape($c.anchor)) {
    Fail "control '$($c.name)': anchor not found in $($c.file) - the control is decoupled from the artifact"
    continue
  }
  $mut = $txt -replace [regex]::Escape($c.anchor), $c.repl.Replace('$','$$')
  Set-Content -Encoding utf8 -Path $target -Value $mut -NoNewline

  if ($c.stage -eq "hygiene") {
    $mHdr = Get-Content (Join-Path $dir "echo_contracts.hpp") -Raw
    $mDecl = Get-DeclaredFreeFunctions $mHdr
    $mUndef = @($mDecl | Where-Object { $linkText -notmatch ('\b' + [regex]::Escape($_) + '\s*\(') })
    if ($mUndef.Count -eq 0) { Fail "control '$($c.name)' did NOT fire - declaration hygiene is vacuous" }
    else { Note "control '$($c.name)' fired (undefined declarations flagged: $($mUndef -join ', '))" }
    continue
  }
  if ($c.stage -eq "coverage") {
    $mHdr = Get-Content (Join-Path $dir "echo_contracts.hpp") -Raw
    $names = @()
    foreach ($m in [regex]::Matches($mHdr, '(?m)^\s*(?:struct|class)\s+([A-Za-z_]\w*)\s*(?:final\s*)?(?:\:[^;{]*)?\{')) { $names += $m.Groups[1].Value }
    $miss = @($names | Sort-Object -Unique | Where-Object { $instText -notmatch ('\b' + [regex]::Escape($_) + '\b') })
    if ($miss.Count -eq 0) { Fail "control '$($c.name)' did NOT fire - the coverage check is vacuous" }
    else { Note "control '$($c.name)' fired (coverage flagged: $($miss -join ', '))" }
    continue
  }

  $fired = $false
  if ($haveMsvc) {
    $rc = Build-Msvc $dir $dir (Join-Path $dir "check_instantiate.cpp") (Join-Path $dir "check_link.cpp") (Join-Path $dir "ctl.exe")
    if ($rc -ne 0) { $fired = $true }
  } elseif ($haveGxx) {
    $rc = Build-Gxx $dir (Join-Path $dir "check_instantiate.cpp") (Join-Path $dir "check_link.cpp") (Join-Path $dir "ctl.exe")
    if ($rc -ne 0) { $fired = $true }
  }
  if (-not $fired) { Fail "control '$($c.name)' did NOT fire - the gate does not detect this class" }
  else { Note "control '$($c.name)' fired" }
}

# ── verdict ──────────────────────────────────────────────────────────────────
if (Test-Path -LiteralPath $workMarker) { Remove-Item -LiteralPath $WorkDir -Recurse -Force -ErrorAction SilentlyContinue }
$dirty = Get-ChildItem $src -Filter *.exe -ErrorAction SilentlyContinue
if ($dirty) { Fail "repro-build: gate left build artifacts in the source tree: $($dirty.Name -join ', ')" }

function Emit-Verdict([int]$code) {
  # MAJOR-4: these two tokens are QUOTED AS THIS SCRIPT'S OUTPUT in `01` s10.2, `13` s0, `14` s0 and
  # `10`'s Wave-0 table. They did not exist. A claimed output that the tool does not produce is a P1
  # violation in miniature, in the revision that declares P1 - so the script now produces them.
  $script:sw.Stop()
  Write-Host ("GATE_EXIT={0} ELAPSED={1}s" -f $code, [math]::Round($script:sw.Elapsed.TotalSeconds,1))
}
if ($script:fail.Count -gt 0) {
  Write-Host "[contracts-compile] FAIL ($($script:fail.Count))"
  Emit-Verdict 1
  exit 1
}
if (-not $haveMsvc) {
  Write-Host "[contracts-compile] NOT-RUN - the PRODUCT toolchain (MSVC) is unavailable. NOT-RUN is never a PASS (13 s1.2)."
  Emit-Verdict 2
  exit 2
}
$arms = @("msvc"); if ($haveGxx) { $arms += "g++" }
Write-Host "[contracts-compile] PASS - compile+link+smoke green on [$($arms -join ', ')]; $($defined.Count) types instantiated; 5/5 controls fired"
Emit-Verdict 0
exit 0

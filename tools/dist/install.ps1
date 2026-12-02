# install.ps1 - installs, updates or removes Code Three, a patch for Need for Speed: Hot Pursuit (2010), on Windows.
# Started by install.bat and uninstall.bat (powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 ...).
#
#   install.ps1                      install or update
#   install.ps1 /uninstall           remove the patch, put back what the install had moved away
#   install.ps1 /gamedir "D:\...\Need for Speed Hot Pursuit"   use this game folder instead of searching the Steam libraries
#
# Copies dinput8.dll, hp.conf (only if there is none) and hp.conf.example next to NFS11.exe. Anything it replaces goes
# into <game folder>\patch-backup\YYYY-MM-DD_HHMMSS first. It never touches the game's own files or the saves.
# Windows PowerShell 5.1 or later. ASCII only (5.1 reads a file without BOM as the ANSI code page).

$ErrorActionPreference = 'Stop'
$AppId = 47870
$Exe = 'NFS11.exe'
$Name = 'Need for Speed: Hot Pursuit'
# Strings in the patch's dinput8.dll: 'Code Three' in every release, 'NFS Hot Pursuit patch' in the test builds before it.
$Marks = @('Code Three', 'NFS Hot Pursuit patch')
$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$Stamp = Get-Date -Format 'yyyy-MM-dd_HHmmss'
$script:Bk = $null

function Say([string]$t) { Write-Host $t }
function Stop-Here([string]$t) { Write-Host ("STOPPED: " + $t); exit 1 }
function P { [IO.Path]::Combine([string[]]$args) }

$Mode = 'install'; $GameDir = ''
for ($i = 0; $i -lt $args.Count; $i++) {
  $a = [string]$args[$i]
  if ($a -match '^(/|-{1,2})?uninstall$') { $Mode = 'uninstall' }
  elseif ($a -match '^(/|-{1,2})game-?dir$') { $i++; if ($i -lt $args.Count) { $GameDir = [string]$args[$i] } }
  else { Stop-Here "unknown option '$a' (use /uninstall or /gamedir FOLDER)" }
}

# ------------------------------------------------------------------ Steam libraries and the game folder
function Get-SteamLibraries {
  $roots = @()
  if ($env:CODETHREE_STEAM_PATH) { $roots += $env:CODETHREE_STEAM_PATH }   # unusual installs and tests
  foreach ($k in 'HKCU:\Software\Valve\Steam', 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam', 'HKLM:\SOFTWARE\Valve\Steam') {
    try {
      $v = Get-ItemProperty -Path $k -ErrorAction Stop
      if ($v.SteamPath) { $roots += ($v.SteamPath -replace '/', '\') }
      if ($v.InstallPath) { $roots += $v.InstallPath }
    } catch { }
  }
  $libs = New-Object System.Collections.Generic.List[string]
  foreach ($r in $roots) {
    if (-not (Test-Path -LiteralPath (P $r 'steamapps'))) { continue }
    $libs.Add($r)
    $vdf = P $r 'steamapps' 'libraryfolders.vdf'
    if (-not (Test-Path -LiteralPath $vdf)) { continue }
    $text = [IO.File]::ReadAllText($vdf)
    foreach ($m in [regex]::Matches($text, '"path"\s+"([^"]+)"')) { $libs.Add($m.Groups[1].Value.Replace('\\', '\')) }
  }
  $seen = @{}; $out = @()
  foreach ($l in $libs) {
    $key = $l.TrimEnd('\', '/').ToLowerInvariant()
    if (-not $seen.ContainsKey($key)) { $seen[$key] = 1; $out += $l }
  }
  return $out
}

function Find-Game {
  foreach ($lib in (Get-SteamLibraries)) {
    $acf = P $lib 'steamapps' "appmanifest_$AppId.acf"
    if (-not (Test-Path -LiteralPath $acf)) { continue }
    $m = [regex]::Match([IO.File]::ReadAllText($acf), '"installdir"\s+"([^"]+)"')
    if (-not $m.Success) { continue }
    $dir = P $lib 'steamapps' 'common' $m.Groups[1].Value
    if (Test-Path -LiteralPath (P $dir $Exe)) { return $dir }
  }
  return $null
}

function Ask-GameDir {
  Say "$Name was not found in the Steam libraries. Choose the game folder (the folder with $Exe)."
  try {
    Add-Type -AssemblyName System.Windows.Forms
    $d = New-Object System.Windows.Forms.FolderBrowserDialog
    $d.Description = "Choose the $Name folder (the folder with $Exe)"
    $d.ShowNewFolderButton = $false
    if ($d.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) { return $d.SelectedPath }
    return ''
  } catch {
    return (Read-Host "Type the game folder and press Enter")
  }
}

if (-not $GameDir) { $GameDir = Find-Game }
if (-not $GameDir) { $GameDir = Ask-GameDir }
if (-not $GameDir) { Stop-Here "no game folder chosen." }
$GameDir = $GameDir.Trim().Trim('"').TrimEnd('\', '/')
if (-not (Test-Path -LiteralPath (P $GameDir $Exe))) { Stop-Here "$Exe is not in $GameDir" }
Say "Code Three, a patch for $Name (2010)"
Say "Game folder: $GameDir"

if (Get-Process -Name 'NFS11' -ErrorAction SilentlyContinue) {
  Stop-Here "$Name is running. Quit the game, then run this again."
}

# The game folder must be writable (Steam's folders usually are; otherwise run as administrator).
try {
  $probe = P $GameDir 'codethree-install.tmp'
  [IO.File]::WriteAllText($probe, 'x'); Remove-Item -LiteralPath $probe -Force
} catch {
  Stop-Here "cannot write into $GameDir. Right-click install.bat and choose 'Run as administrator'."
}

# ------------------------------------------------------------------ helpers
function Test-OursDll([string]$f) {
  try {
    $t = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($f))
    foreach ($m in $Marks) { if ($t.Contains($m)) { return $true } }
    return $false
  } catch { return $false }
}
function Test-Same([string]$a, [string]$b) {
  if (-not ((Test-Path -LiteralPath $a -PathType Leaf) -and (Test-Path -LiteralPath $b -PathType Leaf))) { return $false }
  return (Get-FileHash -LiteralPath $a -Algorithm SHA256).Hash -eq (Get-FileHash -LiteralPath $b -Algorithm SHA256).Hash
}
function Get-BackupDir {
  if ($script:Bk) { return $script:Bk }
  $root = P $GameDir 'patch-backup'
  if (-not (Test-Path -LiteralPath $root)) { New-Item -ItemType Directory -Path $root | Out-Null }
  $b = P $root $Stamp; $n = 2
  while (Test-Path -LiteralPath $b) { $b = P $root "$Stamp-$n"; $n++ }
  New-Item -ItemType Directory -Path $b | Out-Null
  $script:Bk = $b
  return $b
}
# Moves <game>\Name into the backup folder; Kind is 'patch' (ours) or 'foreign' (put back on uninstall).
function Move-Away([string]$Item, [string]$Kind) {
  $b = Get-BackupDir
  Move-Item -LiteralPath (P $GameDir $Item) -Destination (P $b $Item)
  Add-Content -LiteralPath (P $b 'backup.txt') -Value "$Kind $Item" -Encoding ASCII
  Say ("  $Item moved to patch-backup\" + (Split-Path -Leaf $b) + "\")
}
function Copy-In([string]$Src, [string]$Dst) {
  $to = P $GameDir $Dst
  Copy-Item -LiteralPath (P $Here $Src) -Destination "$to.c3-new" -Force
  Move-Item -LiteralPath "$to.c3-new" -Destination $to -Force
  if (Get-Command Unblock-File -ErrorAction SilentlyContinue) {
    try { Unblock-File -LiteralPath $to -ErrorAction SilentlyContinue } catch { }
  }
}

try {
# ------------------------------------------------------------------ uninstall
if ($Mode -eq 'uninstall') {
  $Stamp = "$Stamp-uninstall"
  $dll = P $GameDir 'dinput8.dll'
  if (Test-Path -LiteralPath $dll) {
    if (Test-OursDll $dll) { Move-Away 'dinput8.dll' 'patch' } else { Say "  dinput8.dll is not the patch's; left alone" }
  }
  foreach ($f in 'hp.conf', 'hp.conf.example', 'hp.conf.new', 'hp-patch.log', 'hp-patch.prev.log', 'hp-keys.txt') {
    if (Test-Path -LiteralPath (P $GameDir $f)) { Move-Away $f 'patch' }
  }
  # put back what an install moved away (the newest copy), unless something is there again
  $root = P $GameDir 'patch-backup'
  $dirs = @()
  if (Test-Path -LiteralPath $root) { $dirs = @(Get-ChildItem -LiteralPath $root -Directory | Sort-Object Name -Descending) }
  foreach ($f in @('dinput8.dll')) {
    if (Test-Path -LiteralPath (P $GameDir $f)) { continue }
    foreach ($d in $dirs) {
      $info = P $d.FullName 'backup.txt'
      if (-not (Test-Path -LiteralPath $info)) { continue }
      if (-not (@(Get-Content -LiteralPath $info) -contains "foreign $f")) { continue }
      if (-not (Test-Path -LiteralPath (P $d.FullName $f))) { continue }
      Copy-Item -LiteralPath (P $d.FullName $f) -Destination (P $GameDir $f)
      Say ("  $f put back from patch-backup\" + $d.Name + "\")
      break
    }
  }
  Say "Removed. Left alone: your saves and patch-backup (what the patch replaced; your settings file is in the"
  Say "newest folder there)."
  exit 0
}

# ------------------------------------------------------------------ install / update
foreach ($f in 'dinput8.dll', 'hp.conf.example') {
  if (-not (Test-Path -LiteralPath (P $Here $f))) { Stop-Here "$f is missing next to install.ps1. Unpack the whole zip, then run install.bat from the unpacked folder." }
}

# dinput8.dll
$dll = P $GameDir 'dinput8.dll'
if (Test-Same (P $Here 'dinput8.dll') $dll) {
  Say "  dinput8.dll is already this version"
} else {
  if (Test-Path -LiteralPath $dll) {
    if (Test-OursDll $dll) { Move-Away 'dinput8.dll' 'patch' }
    else { Say "  another dinput8.dll (another mod or loader) is in the game folder:"; Move-Away 'dinput8.dll' 'foreign' }
  }
  Copy-In 'dinput8.dll' 'dinput8.dll'; Say "  dinput8.dll installed"
}

# the settings file: an existing one is the player's and stays; hp.conf.example always holds this version's defaults
if (-not (Test-Path -LiteralPath (P $GameDir 'hp.conf'))) {
  Copy-In 'hp.conf.example' 'hp.conf'; Say "  hp.conf installed (default settings)"
} else {
  Say "  your hp.conf is kept"
}
if (Test-Same (P $Here 'hp.conf.example') (P $GameDir 'hp.conf.example')) {
  Say "  hp.conf.example is already this version"
} else {
  Copy-In 'hp.conf.example' 'hp.conf.example'; Say "  hp.conf.example installed (this version's defaults, with a comment for each key)"
}

if ($script:Bk) { Say "Backup of what was replaced: $script:Bk" }
Say ""
Say "Done. Start $Name from Steam."
Say "Settings in the game: F1, or hold Back (View) on the pad."
exit 0
} catch {
  Stop-Here ("$($_.Exception.Message)")
}

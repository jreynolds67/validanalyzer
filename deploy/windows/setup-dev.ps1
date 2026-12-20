<#
.SYNOPSIS
  Turns the appliance PC into a development box for valid.

.DESCRIPTION
  Run as administrator in PowerShell. Installs the tools (Git, GitHub CLI, Visual
  Studio 2022 Build Tools with C++, ffmpeg, Python 3.12, Claude Code), adds a
  Defender exclusion for the source folder, optionally enables Remote Desktop
  and/or the OpenSSH server restricted to one address, clones the repo, builds
  it, exports the test vectors, copies media and local config from a folder you
  name, and can run the tests.

  Stays manual: signing in to GitHub (gh auth login), signing in to Claude Code,
  and the keys/password on your Mac.
  Needs winget (App Installer). -WhatIf previews every change.

.EXAMPLE
  .\setup-dev.ps1 -AllowFrom 10.1.2.50 -EnableRdp -EnableSsh -MediaFrom \\mac\share\media -LocalFilesFrom \\mac\share\local -WhatIf
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [string]$SrcDir = 'C:\src\validanalyzer',
    [string]$RepoUrl = 'https://github.com/jreynolds67/validanalyzer.git',
    # Address of your Mac, for the Remote Desktop / SSH firewall rules.
    [string]$AllowFrom,
    [switch]$EnableRdp,
    [switch]$EnableSsh,
    # Folder to copy into <SrcDir>\media (the reference media).
    [string]$MediaFrom,
    # Folder holding valid.mac.json / generator_text.json to copy into <SrcDir>\config.
    [string]$LocalFilesFrom,
    [string]$GitName,
    [string]$GitEmail,
    [switch]$SkipInstall,
    [switch]$SkipBuild,
    [switch]$RunTests
)

$ErrorActionPreference = 'Stop'
function Say([string]$m)  { Write-Host "  $m" }
function Step([string]$m) { Write-Host "`n== $m" -ForegroundColor Cyan }
function Warn([string]$m) { Write-Host "  WARNING: $m" -ForegroundColor Yellow }
function Refresh-Path {
    $env:Path = [Environment]::GetEnvironmentVariable('Path', 'Machine') + ';' + [Environment]::GetEnvironmentVariable('Path', 'User')
}
function Run([string]$exe, [string[]]$a) {
    Say "> $exe $($a -join ' ')"
    & $exe @a
    if ($LASTEXITCODE -ne 0) { throw "$exe failed with exit code $LASTEXITCODE" }
}

Step '0. Checks'
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw 'Run from an elevated PowerShell (Run as administrator).' }
if (($EnableRdp -or $EnableSsh) -and -not $AllowFrom) { throw '-EnableRdp / -EnableSsh need -AllowFrom <your Mac address>. They are never opened to everyone.' }
if (-not (Get-Command winget -ErrorAction SilentlyContinue) -and -not $SkipInstall) {
    throw 'winget is missing. Install "App Installer" from the Microsoft Store (or the winget release from GitHub), then run again.'
}
Say 'ok'

# --- 1. Tools -------------------------------------------------------------------------
Step '1. Install tools (winget)'
if (-not $SkipInstall) {
    $pkgs = @(
        @{ id = 'Git.Git';            cmd = 'git' },
        @{ id = 'GitHub.cli';         cmd = 'gh' },
        @{ id = 'Gyan.FFmpeg';        cmd = 'ffmpeg' },
        @{ id = 'Python.Python.3.12'; cmd = 'python' }
    )
    foreach ($p in $pkgs) {
        if (Get-Command $p.cmd -ErrorAction SilentlyContinue) { Say "$($p.id): already installed"; continue }
        if ($PSCmdlet.ShouldProcess($p.id, 'winget install')) {
            Run winget @('install', '-e', '--id', $p.id, '--silent', '--accept-package-agreements', '--accept-source-agreements')
        }
    }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $haveVs = (Test-Path $vswhere) -and (& $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
    if ($haveVs) { Say 'Visual Studio C++ tools: already installed' }
    elseif ($PSCmdlet.ShouldProcess('Visual Studio 2022 Build Tools', 'install with C++ workload (large; takes a while)')) {
        Run winget @('install', '-e', '--id', 'Microsoft.VisualStudio.2022.BuildTools', '--silent', '--accept-package-agreements', '--accept-source-agreements',
            '--override', '--passive --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended')
    }
    if (-not (Get-Command claude -ErrorAction SilentlyContinue) -and $PSCmdlet.ShouldProcess('Claude Code', 'install with the official installer')) {
        try { Invoke-RestMethod https://claude.ai/install.ps1 | Invoke-Expression }
        catch { Warn "Claude Code install failed ($($_.Exception.Message)). Install it from Anthropic's Claude Code page and run `claude` once." }
    }
    Refresh-Path
} else { Say 'skipped' }

# --- 2. Defender, Git identity ----------------------------------------------------------
Step '2. Defender exclusion and Git identity'
$srcRoot = Split-Path $SrcDir -Parent
if ($PSCmdlet.ShouldProcess($srcRoot, 'add Defender exclusion')) {
    try { Add-MpPreference -ExclusionPath $srcRoot -ErrorAction Stop; Say "excluded $srcRoot" }
    catch { Warn "not added: $($_.Exception.Message)" }
}
if ($GitName -and $PSCmdlet.ShouldProcess('git config --global', 'set user.name')) { Run git @('config', '--global', 'user.name', $GitName) }
if ($GitEmail -and $PSCmdlet.ShouldProcess('git config --global', 'set user.email')) { Run git @('config', '--global', 'user.email', $GitEmail) }

# --- 3. Remote access (only from -AllowFrom) ---------------------------------------------------
Step '3. Remote access'
if ($EnableRdp -and $PSCmdlet.ShouldProcess('Remote Desktop', "enable, TCP 3389 only from $AllowFrom, NLA required")) {
    Set-ItemProperty 'HKLM:\System\CurrentControlSet\Control\Terminal Server' -Name fDenyTSConnections -Value 0
    Set-ItemProperty 'HKLM:\System\CurrentControlSet\Control\Terminal Server\WinStations\RDP-Tcp' -Name UserAuthentication -Value 1
    Get-NetFirewallRule -DisplayName 'valid dev RDP' -ErrorAction SilentlyContinue | Remove-NetFirewallRule
    New-NetFirewallRule -DisplayName 'valid dev RDP' -Direction Inbound -Action Allow -Protocol TCP -LocalPort 3389 -RemoteAddress $AllowFrom -Profile Private, Domain | Out-Null
    Say 'Remote Desktop on. Sign in with a Windows account that has a password.'
}
if ($EnableSsh -and $PSCmdlet.ShouldProcess('OpenSSH server', "install, start, TCP 22 only from $AllowFrom")) {
    if ((Get-WindowsCapability -Online -Name 'OpenSSH.Server*' | Select-Object -First 1).State -ne 'Installed') {
        Add-WindowsCapability -Online -Name 'OpenSSH.Server~~~~0.0.1.0' | Out-Null
    }
    Set-Service sshd -StartupType Automatic; Start-Service sshd
    Get-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -ErrorAction SilentlyContinue | Remove-NetFirewallRule
    Get-NetFirewallRule -DisplayName 'valid dev SSH' -ErrorAction SilentlyContinue | Remove-NetFirewallRule
    New-NetFirewallRule -DisplayName 'valid dev SSH' -Direction Inbound -Action Allow -Protocol TCP -LocalPort 22 -RemoteAddress $AllowFrom -Profile Private, Domain | Out-Null
    Say 'OpenSSH server on. Add your Mac public key to C:\ProgramData\ssh\administrators_authorized_keys (admin accounts) or %USERPROFILE%\.ssh\authorized_keys.'
}
if (-not $EnableRdp -and -not $EnableSsh) { Say 'not requested' }

# --- 4. Clone ---------------------------------------------------------------------------------------
Step "4. Repository in $SrcDir"
if (Test-Path (Join-Path $SrcDir '.git')) { Say 'already cloned; leaving it as it is (git pull yourself)' }
elseif ($PSCmdlet.ShouldProcess($SrcDir, "git clone $RepoUrl")) {
    New-Item -ItemType Directory -Path $srcRoot -Force | Out-Null
    Run git @('clone', $RepoUrl, $SrcDir)
}

# --- 5. Media and local files --------------------------------------------------------------------------
Step '5. Media and local config'
if ($MediaFrom) {
    if (-not (Test-Path $MediaFrom)) { Warn "$MediaFrom not found" }
    elseif ($PSCmdlet.ShouldProcess("$SrcDir\media", "copy from $MediaFrom")) {
        robocopy $MediaFrom (Join-Path $SrcDir 'media') /E /NFL /NDL /NJH /NJS /NP | Out-Null
        if ($LASTEXITCODE -ge 8) { throw "robocopy failed ($LASTEXITCODE)" }
        Say 'media copied'
    }
} else { Say 'no -MediaFrom: media tests will skip' }
if ($LocalFilesFrom) {
    foreach ($f in 'valid.mac.json', 'generator_text.json') {
        $src = Join-Path $LocalFilesFrom $f
        if (-not (Test-Path $src)) { Say "$f not in $LocalFilesFrom"; continue }
        $dstName = if ($f -eq 'valid.mac.json') { 'valid.dev.json' } else { $f }
        if ($PSCmdlet.ShouldProcess("$SrcDir\config\$dstName", "copy $f")) { Copy-Item $src (Join-Path $SrcDir "config\$dstName") -Force; Say "$f -> config\$dstName (check its paths)" }
    }
}

# --- 6. Build, vectors, tests ----------------------------------------------------------------------------
Step '6. Build and vectors'
if (-not $SkipBuild -and -not $WhatIfPreference) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products '*' -property installationPath
    if (-not $vs) { throw 'Visual Studio Build Tools not found; re-run after the install finishes.' }
    & "$vs\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -SkipAutomaticLocation
    Push-Location $SrcDir
    try {
        Run cmake @('-S', 'cpp', '-B', 'build\cpp', '-DCMAKE_BUILD_TYPE=Release')
        Run cmake @('--build', 'build\cpp', '--config', 'Release', '-j')
        if (-not (Test-Path '.venv')) { Run python @('-m', 'venv', '.venv') }
        Run '.\.venv\Scripts\python.exe' @('-m', 'pip', 'install', '-q', 'numpy', 'scipy')
        Run '.\.venv\Scripts\python.exe' @('python_deprecated\tests\export_vectors.py')
        if ($RunTests) { Run ctest @('--test-dir', 'build\cpp', '-C', 'Release', '--output-on-failure') }
        else { Say 'Run the tests with: ctest --test-dir build\cpp -C Release --output-on-failure   (about 10 minutes)' }
    } finally { Pop-Location }
} else { Say 'skipped (-WhatIf or -SkipBuild)' }

Step 'Left for you'
Say '1. gh auth login   (lets git push to GitHub)'
Say '2. claude          (sign in; run it inside the repo folder, which holds CLAUDE.md)'
Say '3. On the Mac: connect with Remote Desktop to this address, or ssh with your key.'
Say '4. Dev runs: use web.port 8081 and stop the valid task first if you need the DeckLink card.'

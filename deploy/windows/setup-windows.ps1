<#
.SYNOPSIS
  Sets up a Windows 10/11 machine as a valid appliance (DeckLink IP, ST 2110).

.DESCRIPTION
  Run as administrator from the folder that holds valid.exe and docs\profiles
  (the release zip has both next to this script). It does the Windows side of
  docs/WINDOWS_DEPLOYMENT.md. It does NOT do: BIOS, the Blackmagic Desktop
  Video install, Desktop Video Setup (IP/PTP/NMOS), Cerebrum routing, or
  calibration.

  Every change is announced before it is made. -WhatIf shows them without
  making any. Running it again is safe. -Uninstall reverses the machine
  changes (it keeps your config, logs and calibration.json unless -RemoveFiles).

.EXAMPLE
  .\setup-windows.ps1 -Token 'long-secret' -AllowFrom 10.1.2.30 -WhatIf
  .\setup-windows.ps1 -Token 'long-secret' -AllowFrom 10.1.2.30
  .\setup-windows.ps1 -Uninstall
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [string]$InstallDir = 'C:\valid',
    # Web UI access token (required for install). Operators enter it to change settings.
    [string]$Token,
    # Address of the container host/proxy allowed to reach TCP 8080 (comma list ok).
    [string]$AllowFrom,
    [int]$Port = 8080,
    # Index or name from `valid devices`.
    [string]$Device = '0',
    [string]$Mode = '1080p59.94',
    [string]$NtpServer = 'time.windows.com',
    [string]$NtpFallback = 'time.google.com',
    # valid.exe to install; default is the one beside this script.
    [string]$ExePath,
    [int]$ActiveHoursStart = 6,
    [int]$ActiveHoursEnd = 0,
    [switch]$SkipDriverCheck,
    [switch]$SkipPower,
    [switch]$SkipWindowsUpdate,
    [switch]$SkipDefender,
    [switch]$SkipFirewall,
    [switch]$SkipTask,
    [switch]$Uninstall,
    [switch]$RemoveFiles
)

$ErrorActionPreference = 'Stop'
$TaskName     = 'valid'
$FirewallName = 'valid web UI'
$BmdDir       = Join-Path $env:ProgramFiles 'Blackmagic Design'
$StateFile    = Join-Path $InstallDir 'setup-state.json'
$WuPolicy     = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate\AU'
$WuUx         = 'HKLM:\SOFTWARE\Microsoft\WindowsUpdate\UX\Settings'
$HighPerf     = '8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c'
$Balanced     = '381b4222-f694-41f0-9685-ff5bb260df2e'
$SubPcie      = '501a4d13-42af-4429-9fd1-a8218c268e20'
$AspmSetting  = 'ee12f906-d277-404b-b6da-e5fa1a576df5'
$SubUsb       = '2a737441-1930-4402-8d77-b2bebba308a3'
$UsbSuspend   = '48e6b7a6-50f5-4782-a5d4-53bb8f07e226'

function Say([string]$m)  { Write-Host "  $m" }
function Step([string]$m) { Write-Host "`n== $m" -ForegroundColor Cyan }
function Warn([string]$m) { Write-Host "  WARNING: $m" -ForegroundColor Yellow }

# UTF-8 without a byte-order mark (Set-Content -Encoding UTF8 adds one on Windows PowerShell 5.1).
function Write-Utf8([string]$Path, [string]$Text) { [IO.File]::WriteAllText($Path, $Text, (New-Object Text.UTF8Encoding($false))) }

# What the machine looked like before the first run, so -Uninstall can put it back.
$state = @{ registry = @{}; powerScheme = $null; hibernate = $null }
if (Test-Path $StateFile) {
    try {
        # Windows PowerShell 5.1 has no -AsHashtable, so rebuild the tables by hand.
        $j = Get-Content $StateFile -Raw | ConvertFrom-Json
        $state.powerScheme = $j.powerScheme; $state.hibernate = $j.hibernate
        if ($j.registry) {
            foreach ($p in $j.registry.PSObject.Properties) {
                $state.registry[$p.Name] = @{ existed = [bool]$p.Value.existed; value = $p.Value.value }
            }
        }
    } catch { Warn "could not read $StateFile; starting a new one" }
}
function Save-State {
    if ($WhatIfPreference) { return }
    if (-not (Test-Path $InstallDir)) { New-Item -ItemType Directory -Path $InstallDir | Out-Null }
    Write-Utf8 $StateFile ($state | ConvertTo-Json -Depth 5)
}

# Set a registry value, remembering what was there the first time only.
function Set-Reg([string]$Path, [string]$Name, $Value, [string]$Type = 'DWord') {
    $key = "$Path|$Name"
    $cur = $null; $existed = $false
    if (Test-Path $Path) {
        $p = Get-ItemProperty -Path $Path -Name $Name -ErrorAction SilentlyContinue
        if ($null -ne $p) { $existed = $true; $cur = $p.$Name }
    }
    if ($existed -and $cur -eq $Value) { Say "$Name already $Value"; return }
    if ($PSCmdlet.ShouldProcess("$Path\$Name", "set to $Value")) {
        if (-not $state.registry.ContainsKey($key)) { $state.registry[$key] = @{ existed = $existed; value = $cur } }
        if (-not (Test-Path $Path)) { New-Item -Path $Path -Force | Out-Null }
        New-ItemProperty -Path $Path -Name $Name -Value $Value -PropertyType $Type -Force | Out-Null
        Say "$Name = $Value"
    }
}
function Restore-Reg {
    foreach ($key in @($state.registry.Keys)) {
        $path, $name = $key -split '\|', 2
        $old = $state.registry[$key]
        if ($PSCmdlet.ShouldProcess("$path\$name", 'restore')) {
            if ($old.existed) { Set-ItemProperty -Path $path -Name $name -Value $old.value; Say "$name restored to $($old.value)" }
            else { Remove-ItemProperty -Path $path -Name $name -ErrorAction SilentlyContinue; Say "$name removed" }
        }
    }
}

# --- 0. Preconditions -------------------------------------------------------
Step '0. Checks'
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw 'Run this from an elevated PowerShell (Run as administrator).' }
if (-not [Environment]::Is64BitOperatingSystem) { throw 'valid needs 64-bit Windows.' }
$os = Get-CimInstance Win32_OperatingSystem
Say "$($os.Caption) build $($os.BuildNumber)"

# --- Uninstall ---------------------------------------------------------------
if ($Uninstall) {
    Step 'Uninstall'
    if (Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue) {
        if ($PSCmdlet.ShouldProcess("scheduled task $TaskName", 'stop and remove')) {
            Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
            Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false; Say 'task removed'
        }
    }
    if (Get-NetFirewallRule -DisplayName $FirewallName -ErrorAction SilentlyContinue) {
        if ($PSCmdlet.ShouldProcess("firewall rule $FirewallName", 'remove')) { Remove-NetFirewallRule -DisplayName $FirewallName; Say 'firewall rule removed' }
    }
    try {
        foreach ($p in @($InstallDir, $BmdDir)) {
            if ($PSCmdlet.ShouldProcess("Defender exclusion $p", 'remove')) { Remove-MpPreference -ExclusionPath $p -ErrorAction Stop }
        }
        Say 'Defender exclusions removed'
    } catch { Warn "Defender exclusions not removed: $($_.Exception.Message)" }
    Restore-Reg
    if ($state.powerScheme -and $PSCmdlet.ShouldProcess('power plan', "back to $($state.powerScheme)")) { powercfg /setactive $state.powerScheme | Out-Null; Say 'power plan restored' }
    elseif ($PSCmdlet.ShouldProcess('power plan', 'back to Balanced')) { powercfg /setactive $Balanced | Out-Null }
    if ($RemoveFiles -and (Test-Path $InstallDir) -and $PSCmdlet.ShouldProcess($InstallDir, 'delete')) {
        Remove-Item -Recurse -Force $InstallDir; Say "$InstallDir deleted"
    } else { Say "$InstallDir kept (config, logs, calibration.json). Add -RemoveFiles to delete it." }
    Say 'Sleep/disk/monitor timeouts set to never by the install are not reverted; change them in Power Options if you want them back.'
    return
}

# --- parameters needed for install ---------------------------------------------
if (-not $Token)     { throw 'Give -Token (the web UI access token).' }
if (-not $AllowFrom -and -not $SkipFirewall) { throw 'Give -AllowFrom <container host IP>, or -SkipFirewall.' }

# --- 1. Desktop Video ------------------------------------------------------------
Step '1. Blackmagic Desktop Video'
if (-not $SkipDriverCheck) {
    $keys = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*', 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*'
    $dv = Get-ItemProperty $keys -ErrorAction SilentlyContinue | Where-Object { $_.DisplayName -like 'Blackmagic Desktop Video*' } | Select-Object -First 1
    if (-not $dv) { throw 'Blackmagic Desktop Video is not installed. Install 16.6 from Blackmagic, reboot, then run this again (or pass -SkipDriverCheck).' }
    Say "$($dv.DisplayName) $($dv.DisplayVersion)"
    if ($dv.DisplayVersion -notlike '16.6*') { Warn 'The guide pins Desktop Video 16.6. Record this version with any calibration.' }
} else { Say 'skipped' }

# --- 2. Files --------------------------------------------------------------------------
Step "2. Files in $InstallDir"
$here = $PSScriptRoot
if (-not $ExePath) { $ExePath = Join-Path $here 'valid.exe' }
$profilesSrc = Join-Path $here 'docs\profiles'
if (-not (Test-Path $ExePath)) { throw "valid.exe not found at $ExePath. Run this from the unzipped release folder or pass -ExePath." }
if (-not (Test-Path $profilesSrc)) { throw "Profiles not found at $profilesSrc. Run this from the unzipped release folder." }
foreach ($d in @('', 'config', 'docs\profiles', 'logs')) {
    $p = Join-Path $InstallDir $d
    if (-not (Test-Path $p) -and $PSCmdlet.ShouldProcess($p, 'create folder')) { New-Item -ItemType Directory -Path $p -Force | Out-Null }
}
$exeDst = Join-Path $InstallDir 'valid.exe'
if ($PSCmdlet.ShouldProcess($exeDst, 'copy valid.exe')) {
    if (Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue) { Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue; Start-Sleep 2 }
    Copy-Item $ExePath $exeDst -Force; Say "valid.exe copied"
}
if ($PSCmdlet.ShouldProcess((Join-Path $InstallDir 'docs\profiles'), 'copy profiles')) {
    Copy-Item (Join-Path $profilesSrc '*') (Join-Path $InstallDir 'docs\profiles') -Recurse -Force; Say 'profiles copied'
}

# --- 3. Config ------------------------------------------------------------------------------
Step '3. Config'
$cfg = [ordered]@{
    input            = [ordered]@{ type = 'decklink'; device = $Device; mode = $Mode; channels = 16 }
    profile_dir      = '../docs/profiles'
    calibration      = '../calibration.json'
    channel_labels   = [ordered]@{}
    log              = [ordered]@{ stdout = $false; file = '../logs/valid.jsonl' }
    clock            = [ordered]@{ ntp_server = $NtpServer; fallback_server = $NtpFallback; interval_s = 64 }
    status_interval_s = 10
    web              = [ordered]@{
        enabled = $true; host = '0.0.0.0'; port = $Port
        preview  = [ordered]@{ enabled = $true; fps = 30; width = 1280; quality = 70; color = $true }
        controls = [ordered]@{ enabled = $true; token = $Token }
    }
}
1..16 | ForEach-Object { $cfg.channel_labels["$_"] = "Grp$([math]::Ceiling($_ / 2)) $(if ($_ % 2) {'L'} else {'R'})" }
$cfgPath = Join-Path $InstallDir 'config\valid.json'
if (Test-Path $cfgPath) {
    $cfgPath = "$cfgPath.new"
    Say 'config\valid.json exists and is left alone; writing valid.json.new for you to compare'
}
if ($PSCmdlet.ShouldProcess($cfgPath, 'write config')) {
    Write-Utf8 $cfgPath ($cfg | ConvertTo-Json -Depth 6)
    # Hold the token to administrators and SYSTEM only.
    icacls $cfgPath /inheritance:r /grant:r 'Administrators:(F)' 'SYSTEM:(F)' | Out-Null
    Say "wrote $cfgPath (readable by Administrators and SYSTEM only)"
}

# --- 4. Power ------------------------------------------------------------------------------------
Step '4. Power'
if (-not $SkipPower) {
    $cur = (powercfg /getactivescheme) -replace '.*GUID:\s*([0-9a-f-]+).*', '$1'
    if (-not $state.powerScheme) { $state.powerScheme = $cur }
    if ($PSCmdlet.ShouldProcess('power plan', 'High performance, never sleep, no PCIe/USB power saving')) {
        if (-not ((powercfg /list) -match $HighPerf)) { powercfg -duplicatescheme $HighPerf | Out-Null }
        powercfg /setactive $HighPerf
        powercfg /change standby-timeout-ac 0
        powercfg /change monitor-timeout-ac 0
        powercfg /change disk-timeout-ac 0
        powercfg /change hibernate-timeout-ac 0
        powercfg /hibernate off
        powercfg /setacvalueindex $HighPerf $SubPcie $AspmSetting 0
        powercfg /setacvalueindex $HighPerf $SubUsb $UsbSuspend 0
        powercfg /setactive $HighPerf
        Say 'High performance; sleep, hibernate, disk and monitor timeouts never; PCIe link power saving off; USB selective suspend off'
    }
} else { Say 'skipped' }

# --- 5. Windows Update ------------------------------------------------------------------------------
Step '5. Windows Update (notify only, no automatic restart)'
if (-not $SkipWindowsUpdate) {
    Set-Reg $WuPolicy 'NoAutoUpdate' 0
    Set-Reg $WuPolicy 'AUOptions' 2                       # notify before download and install
    Set-Reg $WuPolicy 'NoAutoRebootWithLoggedOnUsers' 1
    Set-Reg $WuUx 'ActiveHoursStart' $ActiveHoursStart
    Set-Reg $WuUx 'ActiveHoursEnd' $ActiveHoursEnd
    Say 'Updates now wait for you. Install them on your schedule and reboot yourself.'
} else { Say 'skipped' }

# --- 6. Defender ------------------------------------------------------------------------------------------
Step '6. Defender exclusions'
if (-not $SkipDefender) {
    try {
        foreach ($p in @($InstallDir, $BmdDir)) {
            if ($PSCmdlet.ShouldProcess($p, 'add Defender exclusion')) { Add-MpPreference -ExclusionPath $p -ErrorAction Stop; Say "excluded $p" }
        }
    } catch { Warn "Defender exclusions not added (another antivirus may manage this): $($_.Exception.Message)" }
} else { Say 'skipped' }

# --- 7. Firewall --------------------------------------------------------------------------------------------
Step "7. Firewall: TCP $Port from $AllowFrom"
if (-not $SkipFirewall) {
    if ($PSCmdlet.ShouldProcess($FirewallName, "inbound TCP $Port from $AllowFrom (Private, Domain)")) {
        Get-NetFirewallRule -DisplayName $FirewallName -ErrorAction SilentlyContinue | Remove-NetFirewallRule
        New-NetFirewallRule -DisplayName $FirewallName -Direction Inbound -Action Allow -Protocol TCP -LocalPort $Port `
            -RemoteAddress ($AllowFrom -split ',\s*') -Profile Private, Domain | Out-Null
        Say 'rule added. NMOS and mDNS rules are not touched; Desktop Video owns those.'
    }
} else { Say 'skipped' }

# --- 8. Start at boot --------------------------------------------------------------------------------------------
Step '8. Scheduled task "valid"'
if (-not $SkipTask) {
    if ($PSCmdlet.ShouldProcess($TaskName, 'create task (at startup, restart on failure)')) {
        $action   = New-ScheduledTaskAction -Execute $exeDst -Argument "run --config `"$(Join-Path $InstallDir 'config\valid.json')`"" -WorkingDirectory $InstallDir
        $trigger  = New-ScheduledTaskTrigger -AtStartup; $trigger.Delay = 'PT30S'
        $princ    = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
        $settings = New-ScheduledTaskSettingsSet -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1) `
            -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable
        Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Principal $princ -Settings $settings -Force | Out-Null
        Say 'task created: SYSTEM, at startup + 30 s, restart every minute on failure'
        Say 'It will start at the next boot. To start it now: Start-ScheduledTask -TaskName valid'
    }
} else { Say 'skipped' }

Save-State

# --- 9. Check --------------------------------------------------------------------------------------------------
Step '9. valid.exe check'
if (-not $WhatIfPreference) {
    & $exeDst version
    Say '--- valid devices ---'
    & $exeDst devices
    Say ''
    Say 'Next (by hand): Desktop Video Setup (IP, PTP, NMOS), Cerebrum route, then Start-ScheduledTask -TaskName valid.'
    Say "Web UI: http://<this machine>:$Port/  (token in $cfgPath)"
}

# Live log window for the Windows appliance: follows VALID's log file and
# prints it as readable lines. It only reads the file, so closing the window
# (or pausing it by selecting text) never affects VALID.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File valid-live-log.ps1 [-Log <file.jsonl>]
param(
    [string]$Log = 'C:\valid\logs\valid-loopback.jsonl',
    [int]$ForSeconds = 0          # 0: until the window is closed
)

$ErrorActionPreference = 'Stop'
try { $Host.UI.RawUI.WindowTitle = 'VALID live log' } catch {}
$states = @{}                     # last status shown per input and channel
$quietAfterS = 25                 # VALID writes a status line every 10 s

function Write-Line($time, $color, $text) {
    Write-Host ('{0}  ' -f $time.ToString('HH:mm:ss')) -ForegroundColor DarkGray -NoNewline
    Write-Host $text -ForegroundColor $color
}

function Show-Entry([string]$line) {
    # Every reading of every channel is in the file; here the 10 s summary
    # is enough, and skipping them keeps this window's load near zero.
    if ($line.Contains('"type":"measurement"')) { return }
    try { $e = $line | ConvertFrom-Json } catch { return }
    $t = if ($e.t) { ([datetimeoffset]$e.t).LocalDateTime } else { Get-Date }
    $in = if ($e.inputs -gt 1) { "input $($e.input): " } else { '' }
    switch ($e.type) {
        'start'   { $states.Clear(); Write-Line $t 'Cyan' "VALID $($e.version) started. $($e.format), $($e.source)" }
        'stop'    { Write-Line $t 'Yellow' "VALID stopped. $($e.reason)" }
        'error'   { Write-Line $t 'Red' "ERROR: $($e.message)" }
        'event'   {
            $color = if ($e.text -match 'discontinuity|dropped|no input|warning|late') { 'Yellow' } else { 'Gray' }
            Write-Line $t $color "$in$($e.text)"
        }
        'control' {
            $what = @($e.id, $e.value) | Where-Object { $null -ne $_ -and "$_" -ne '' }
            Write-Line $t 'Cyan' "Used on the page: $($what -join " ") (from $($e.peer))"
        }
        'status'  {
            $locked = 0; $worst = $null; $worstCh = 0
            foreach ($c in $e.channels) {
                $key = "$($e.input)/$($c.channel)"
                if ($states.ContainsKey($key) -and $states[$key] -ne $c.status) {
                    $color = if ($c.status -eq 'LOCKED') { 'Green' } else { 'Yellow' }
                    Write-Line $t $color "${in}ch $($c.channel) $($c.label): $($states[$key]) -> $($c.status)"
                }
                $states[$key] = $c.status
                if ($c.status -eq 'LOCKED') { $locked++ }
                $v = if ($null -ne $c.offset_ms) { $c.offset_ms } else { $c.raw_ms }
                if ($null -ne $v -and ($null -eq $worst -or [math]::Abs($v) -gt [math]::Abs($worst))) { $worst = $v; $worstCh = $c.channel }
            }
            $total = @($e.channels).Count
            $far = if ($null -ne $worst) { ', largest offset {0:+0.00;-0.00;0.00} ms (ch {1})' -f $worst, $worstCh } else { '' }
            $clock = if ($e.clock -and -not $e.clock.synced) { ', time server not reached' } else { '' }
            $color = if ($e.state -eq 'RUNNING' -and $total -and $locked -eq $total) { 'Green' } else { 'Yellow' }
            Write-Line $t $color "$in$($e.state) $($e.format): $locked of $total LOCKED$far$clock"
            if ($e.log_error) { Write-Line $t 'Red' "LOG ERROR: $($e.log_error)" }
        }
    }
}

# Shared for delete too: VALID renames the file once a day, and a reader
# without that would stop it from doing so.
function Open-Log([string]$path) {
    [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]'ReadWrite, Delete')
}

Write-Host 'VALID live log. Closing this window does not stop VALID.' -ForegroundColor White
Write-Host "Every reading is in $Log`n" -ForegroundColor DarkGray

$fs = $null; $rest = ''; $buf = New-Object byte[] 262144
$decoder = [Text.Encoding]::UTF8.GetDecoder(); $chars = New-Object char[] 262145
$began = Get-Date; $lastData = Get-Date; $quiet = $false; $first = $true
while (-not $ForSeconds -or ((Get-Date) - $began).TotalSeconds -lt $ForSeconds) {
    try {
        if (-not $fs) {
            $fs = Open-Log $Log
            $decoder.Reset(); $rest = ''
            if ($first) {         # the last couple of minutes, not the whole day
                $back = [math]::Min($fs.Length, 400000)
                $null = $fs.Seek(-$back, [IO.SeekOrigin]::End)
                if ($back -lt $fs.Length) { while (($b = $fs.ReadByte()) -ge 0 -and $b -ne 10) {} }
                $first = $false
            }
        }
        $n = $fs.Read($buf, 0, $buf.Length)
        if ($n -gt 0) {
            $lastData = Get-Date
            if ($quiet) { $quiet = $false; Write-Line (Get-Date) 'Green' 'VALID is writing to the log again.' }
            $k = $decoder.GetChars($buf, 0, $n, $chars, 0)
            $lines = ($rest + (New-Object string ($chars, 0, $k))).Split("`n")
            $rest = $lines[-1]
            for ($i = 0; $i -lt $lines.Count - 1; $i++) { if ($lines[$i].Trim()) { Show-Entry $lines[$i] } }
            continue
        }
        # Nothing new: a new file under the same name means the daily rename.
        $now = Get-Item -LiteralPath $Log -ErrorAction SilentlyContinue
        if ($now -and ($now.Length -lt $fs.Position)) { $fs.Dispose(); $fs = $null; continue }
    } catch {
        if ($fs) { $fs.Dispose(); $fs = $null }
    }
    if (-not $quiet -and ((Get-Date) - $lastData).TotalSeconds -gt $quietAfterS) {
        $quiet = $true
        Write-Line (Get-Date) 'Red' "Nothing new in the log for $quietAfterS s. VALID may be stopped."
    }
    Start-Sleep -Milliseconds 500
}
if ($fs) { $fs.Dispose() }

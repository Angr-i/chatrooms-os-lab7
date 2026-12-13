# Інтеграційні тести T1–T6 для ChatRooms (Windows PowerShell 5.1+).
# Запуск із кореня проєкту: powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1
# Кожен тест запускає власний сервер (і, отже, власний HistoryService) з окремими каталогами data/ і logs/.
# Кроки клієнтів узгоджуються подіями протоколу (WAIT_EVT) та іменованими подіями тестового сценарію, без довільних sleep.
param([int]$Port = 50707, [string[]]$Only = @())

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Bin = Join-Path $Root 'build'
$Scen = Join-Path $PSScriptRoot 'scenarios'
$Out = Join-Path $Root 'results\tests'
foreach ($exe in 'server', 'client', 'history') {
    if (-not (Test-Path "$Bin\$exe.exe")) { throw "немає $Bin\$exe.exe — спочатку build.ps1" }
}
if (Get-Process server, client, history -ErrorAction SilentlyContinue) {
    throw 'вже запущені server/client/history — завершіть їх перед тестами'
}
New-Item -ItemType Directory -Force $Out | Out-Null

$script:Results = @()
$script:Signals = @()

function Start-Proc([string]$Exe, [string]$ArgLine, [string]$Name) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $Bin "$Exe.exe"
    $psi.Arguments = $ArgLine
    $psi.WorkingDirectory = $Root
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
    $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
    $p = [Diagnostics.Process]::Start($psi)
    # Асинхронне читання не дає процесу заблокуватися на заповненому каналі stdout.
    [pscustomobject]@{ Name = $Name; P = $p; Pid = $p.Id; Out = $p.StandardOutput.ReadToEndAsync(); Err = $p.StandardError.ReadToEndAsync(); Text = $null }
}

function Start-Client([string]$Id, [string]$ScriptName, [string]$Dir, [string]$Name = $Id) {
    $a = "--port $Port --id $Id --wait-server 5000 --logs `"$Dir\logs`""
    if ($ScriptName) { $a += " --script `"$Scen\$ScriptName`"" }
    Start-Proc 'client' $a $Name
}

function Wait-Proc($x, [int]$Ms = 30000) {
    if (-not $x.P.WaitForExit($Ms)) { $x.P.Kill(); $x.P.WaitForExit() }
    $x.P.WaitForExit()
    $x.Text = $x.Out.Result + $x.Err.Result
    return $x.P.ExitCode
}

function Save-Log($x, [string]$Dir) {
    if ($null -eq $x.Text) { $x.Text = $x.Out.Result + $x.Err.Result }
    [IO.File]::WriteAllText("$Dir\$($x.Name).log", $x.Text, (New-Object Text.UTF8Encoding($false)))
}

function Get-Signal([string]$Name) {
    $h = New-Object Threading.EventWaitHandle($false, [Threading.EventResetMode]::ManualReset, "Local\lab7_$Name")
    $script:Signals += $h
    $h
}
function Wait-Signal([string]$Name, [int]$Ms = 15000) {
    if (-not (Get-Signal $Name).WaitOne($Ms)) { throw "не дочекався сигналу $Name" }
}
function Set-Signal([string]$Name) { [void](Get-Signal $Name).Set() }
function Clear-Signals { foreach ($h in $script:Signals) { $h.Dispose() }; $script:Signals = @() }

function Start-Server([string]$Dir) {
    if (Test-Path $Dir) { Remove-Item -Recurse -Force $Dir }
    New-Item -ItemType Directory -Force $Dir | Out-Null
    Start-Proc 'server' "--port $Port --data `"$Dir\data`" --logs `"$Dir\logs`"" 'server'
}
function Stop-Server($srv) {
    if (-not $srv.P.HasExited) { $srv.P.StandardInput.WriteLine('quit'); $srv.P.StandardInput.Flush() }
    Wait-Proc $srv 15000
}

function Get-Helper($srv) {
    Get-CimInstance Win32_Process -Filter "ParentProcessId=$($srv.Pid) AND Name='history.exe'"
}

function Merge-Journals([string]$Dir) {
    $rows = @()
    $header = $null
    foreach ($f in Get-ChildItem "$Dir\logs\journal_*.csv" -ErrorAction SilentlyContinue) {
        $lines = Get-Content $f.FullName -Encoding UTF8
        if (-not $header) { $header = $lines[0] }
        $rows += $lines | Select-Object -Skip 1
    }
    if ($header) { (@($header) + ($rows | Sort-Object)) | Set-Content "$Dir\journal.csv" -Encoding UTF8 }
}

function Add-Result([string]$Test, [bool]$Ok, [string]$Details) {
    $script:Results += [pscustomobject]@{ Test = $Test; Result = $(if ($Ok) { 'PASS' } else { 'FAIL' }); Details = $Details }
    $color = if ($Ok) { 'Green' } else { 'Red' }
    Write-Host ("{0}: {1} — {2}" -f $Test, $(if ($Ok) { 'PASS' } else { 'FAIL' }), $Details) -ForegroundColor $color
}

function Run-Test([string]$Name, [scriptblock]$Body) {
    if ($Only.Count -and ($Only -notcontains $Name)) { return }
    Write-Host "=== $Name ===" -ForegroundColor Cyan
    $dir = Join-Path $Out $Name
    $procs = New-Object System.Collections.ArrayList
    # Іменовані події сценаріїв створюються наперед і живуть до кінця тесту: сигнал не зникне,
    # якщо процес, що його подав, завершиться раніше, ніж інший процес відкриє подію.
    Get-ChildItem "$Scen\$($Name.ToLower())_*.txt" | ForEach-Object {
        foreach ($m in [regex]::Matches((Get-Content $_.FullName -Raw), '(?m)^\s*(?:SIGNAL|WAIT_SIG)\s+(\S+)')) {
            [void](Get-Signal $m.Groups[1].Value)
        }
    }
    try {
        & $Body $dir $procs
    } catch {
        Add-Result $Name $false "виняток: $($_.Exception.Message)"
    } finally {
        foreach ($x in $procs) {
            if (-not $x.P.HasExited) { try { $x.P.Kill() } catch {} }
            [void](Wait-Proc $x 5000)
            Save-Log $x $dir
        }
        Clear-Signals
        Merge-Journals $dir
    }
}

# ---------------- T1. IPC ----------------
Run-Test 'T1' {
    param($dir, $procs)
    $srv = Start-Server $dir; [void]$procs.Add($srv)
    $cl = foreach ($id in 'A', 'B', 'C') { $c = Start-Client $id "t1_$id.txt" $dir; [void]$procs.Add($c); $c }
    foreach ($id in 'A', 'B', 'C') { Wait-Signal "t1_${id}_probed" }
    # Усі п'ять процесів працюють одночасно; PPID помічника = PID сервера.
    $list = Get-CimInstance Win32_Process -Filter "Name='server.exe' OR Name='history.exe' OR Name='client.exe'" |
        Select-Object Name, ProcessId, ParentProcessId | Sort-Object Name, ProcessId
    $table = ($list | Format-Table -AutoSize | Out-String).Trim()
    $table | Set-Content "$dir\processes.txt" -Encoding UTF8
    Write-Host $table
    $helper = Get-Helper $srv
    Set-Signal 't1_release'
    $codes = $cl | ForEach-Object { Wait-Proc $_ }
    $sc = Stop-Server $srv
    $ok = ($list.Count -eq 5) -and $helper -and (($codes | Where-Object { $_ -ne 0 }).Count -eq 0) -and $sc -eq 0
    $tokens = ($cl | ForEach-Object { if ($_.Text -match 'RES;\d+;OK;(tok\w)') { "$($_.Name)->$($Matches[1])" } }) -join ', '
    Add-Result 'T1' $ok ("процесів: {0}; server PID {1}, history PID {2} (PPID {3}); клієнти A/B/C PID {4}; PROBE: {5}" -f `
            $list.Count, $srv.Pid, $helper.ProcessId, $helper.ParentProcessId, (($cl | ForEach-Object { $_.Pid }) -join '/'), $tokens)
}

# ---------------- T2. Контрольний сценарій ----------------
Run-Test 'T2' {
    param($dir, $procs)
    $srv = Start-Server $dir; [void]$procs.Add($srv)
    $a = Start-Client 'A' 't2_A.txt' $dir; [void]$procs.Add($a)
    $b = Start-Client 'B' 't2_B.txt' $dir; [void]$procs.Add($b)
    $c = Start-Client 'C' 't2_C.txt' $dir; [void]$procs.Add($c)
    Wait-Signal 't2_B_ready' 20000
    $b.P.Kill()   # крок 3: B від'єднано без QUIT
    [void](Wait-Proc $b)
    Wait-Signal 't2_A_sawLeave'
    $b2 = Start-Client 'B' 't2_B2.txt' $dir 'B_reconnect'; [void]$procs.Add($b2)
    $codes = @((Wait-Proc $a), (Wait-Proc $c), (Wait-Proc $b2))
    $sc = Stop-Server $srv
    $rows = Import-Csv "$dir\data\history.csv"
    $ids = ($rows | ForEach-Object { $_.msg_id }) -join ','
    $helperExit = $srv.Text -match 'HistoryService \(PID \d+\) завершився з кодом 0'
    $ok = (($codes | Where-Object { $_ -ne 0 }).Count -eq 0) -and $ids -eq 'M1,M2,M3' -and $sc -eq 0 -and $helperExit
    Add-Result 'T2' $ok "коди A/C/B': $($codes -join '/'); history.csv: $ids; сервер: код $sc; HistoryService завершився з кодом 0: $helperExit"
}

# ---------------- T3. Конкурентність ----------------
Run-Test 'T3' {
    param($dir, $procs)
    $srv = Start-Server $dir; [void]$procs.Add($srv)
    $cl = foreach ($id in 'A', 'B', 'C') { $x = Start-Client $id "t3_$id.txt" $dir; [void]$procs.Add($x); $x }
    foreach ($id in 'A', 'B', 'C') { Wait-Signal "t3_${id}_ready" }
    Set-Signal 't3_go'   # A і B надсилають майже одночасно
    foreach ($id in 'A', 'B', 'C') { Wait-Signal "t3_${id}_done" }
    Set-Signal 't3_end'
    $codes = $cl | ForEach-Object { Wait-Proc $_ }
    [void](Stop-Server $srv)
    $csv = ((Import-Csv "$dir\data\history.csv") | ForEach-Object { $_.msg_id }) -join ','
    $hist = if ($cl[2].Text -match 'RES;\d+;OK;study;(X\d\|[^\r\n]*)') { ($Matches[1] -split ',' | ForEach-Object { ($_ -split '\|')[0] }) -join ',' } else { '' }
    $evts = ([regex]::Matches($cl[2].Text, 'EVT;MESSAGE;study;(X\d)') | ForEach-Object { $_.Groups[1].Value }) -join ','
    $ok = (($codes | Where-Object { $_ -ne 0 }).Count -eq 0) -and $csv -eq $hist -and $csv -eq $evts -and ($csv -eq 'X1,X2' -or $csv -eq 'X2,X1')
    Add-Result 'T3' $ok "обидва SEND = OK; порядок history.csv: $csv; HISTORY у C: $hist; порядок подій у C: $evts"
}

# ---------------- T4. Валідація ----------------
Run-Test 'T4' {
    param($dir, $procs)
    $srv = Start-Server $dir; [void]$procs.Add($srv)
    $a = Start-Client 'A' 't4_A.txt' $dir; [void]$procs.Add($a)
    $b = Start-Client 'B' 't4_B.txt' $dir; [void]$procs.Add($b)
    Wait-Signal 't4_A_done'
    $dup = Start-Client 'A' '' $dir 'A_duplicate'; [void]$procs.Add($dup)   # одночасний повторний ID
    $dupCode = Wait-Proc $dup
    Set-Signal 't4_dup_checked'
    $codes = @((Wait-Proc $a), (Wait-Proc $b))
    [void](Stop-Server $srv)
    $errs = ([regex]::Matches($a.Text + $b.Text + $dup.Text, 'RES;\d+;ERR;(\w+)') | ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique) -join ', '
    $ok = (($codes | Where-Object { $_ -ne 0 }).Count -eq 0) -and $dupCode -eq 3 -and ($srv.Text -match 'FRAME_TOO_LONG')
    Add-Result 'T4' $ok "коди A/B: $($codes -join '/'); повторний HELLO A -> код $dupCode (DUPLICATE); отримані помилки: $errs; після помилок PROBE = OK"
}

# ---------------- T5. Розрив ----------------
Run-Test 'T5' {
    param($dir, $procs)
    $srv = Start-Server $dir; [void]$procs.Add($srv)
    $a = Start-Client 'A' 't5_A.txt' $dir; [void]$procs.Add($a)
    $c = Start-Client 'C' 't5_C.txt' $dir; [void]$procs.Add($c)
    $b = Start-Client 'B' 't5_B.txt' $dir; [void]$procs.Add($b)
    Wait-Signal 't5_B_ready'
    $b.P.Kill()   # закрити власний клієнт без QUIT
    [void](Wait-Proc $b)
    $codes = @((Wait-Proc $a), (Wait-Proc $c))
    $srv.P.StandardInput.WriteLine('state')
    $sc = Stop-Server $srv
    $disc = if ($srv.Text -match '(клієнт B від''єднався: [^\r\n]*)') { $Matches[1] } else { 'не знайдено' }
    $state = if ($srv.Text -match '(стан: [^\r\n]*)') { $Matches[1] } else { '' }
    $ok = (($codes | Where-Object { $_ -ne 0 }).Count -eq 0) -and $disc -ne 'не знайдено' -and $sc -eq 0
    $members = if ($c.Text -match 'RES;\d+;OK;study;(A,C)\s') { $Matches[1] } else { '?' }
    Add-Result 'T5' $ok "сервер: $disc; A і C отримали EVT;LEAVE і продовжили обмін; учасники study після розриву: $members; $state"
}

# ---------------- T6. Помічник ----------------
Run-Test 'T6' {
    param($dir, $procs)
    $srv = Start-Server $dir; [void]$procs.Add($srv)
    $a = Start-Client 'A' 't6_A.txt' $dir; [void]$procs.Add($a)
    $c = Start-Client 'C' 't6_C.txt' $dir; [void]$procs.Add($c)
    Wait-Signal 't6_A_ready'; Wait-Signal 't6_C_ready'
    $h = Get-Helper $srv
    Stop-Process -Id $h.ProcessId -Force   # завершити власний допоміжний процес
    Wait-Process -Id $h.ProcessId -ErrorAction SilentlyContinue
    $sw = [Diagnostics.Stopwatch]::StartNew()
    Set-Signal 't6_killed'
    $codes = @((Wait-Proc $a), (Wait-Proc $c))
    $sw.Stop()
    $sc = Stop-Server $srv
    $ok = (($codes | Where-Object { $_ -ne 0 }).Count -eq 0) -and $sw.Elapsed.TotalSeconds -lt 10 -and $sc -eq 0
    Add-Result 'T6' $ok ("history PID {0} завершено; PROBE/SEND/HISTORY -> HELPER_ERROR, JOIN працює; відмова за {1:N2} с без зависання; сервер завершився з кодом {2}" -f $h.ProcessId, $sw.Elapsed.TotalSeconds, $sc)
}

$Results | ForEach-Object { "{0}  {1}  {2}" -f $_.Test, $_.Result, $_.Details } | Set-Content "$Out\summary.txt" -Encoding UTF8
Write-Host ''
Get-Content "$Out\summary.txt" -Encoding UTF8
if ($Results | Where-Object { $_.Result -ne 'PASS' }) { exit 1 }

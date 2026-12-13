# Дослід продуктивності T7: N = 1, 5, 10 з'єднань, по 50 PROBE на з'єднання.
# Для кожного N сервер запускається заново (однаковий стан), у тихому режимі (--quiet).
# Запуск із кореня проєкту: powershell -ExecutionPolicy Bypass -File tests\bench.ps1 [-Repeat 3]
param([int]$Port = 50707, [int]$Count = 50, [int]$Repeat = 1)

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Bin = Join-Path $Root 'build'
$Out = Join-Path $Root 'results\bench'
if (Test-Path $Out) { Remove-Item -Recurse -Force $Out }
New-Item -ItemType Directory -Force $Out | Out-Null
$csv = Join-Path $Out 'bench.csv'

# Умови досліду
$cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1)
$os = Get-CimInstance Win32_OperatingSystem
$ramKb = [math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1KB)
$gpp = (& g++ --version | Select-Object -First 1)
$env_info = @(
    "ОС: $($os.Caption) (збірка $($os.BuildNumber)), нативно"
    "CPU: $($cpu.Name.Trim()), логічних процесорів: $($cpu.NumberOfLogicalProcessors)"
    "RAM: $ramKb КБ"
    "Компілятор: $gpp, -O2 (build.ps1)"
    "Кількість PROBE на з'єднання: $Count; повторів для кожного N: $Repeat"
)
$env_info | Set-Content "$Out\environment.txt" -Encoding UTF8
$env_info | ForEach-Object { Write-Host $_ }

foreach ($r in 1..$Repeat) {
    foreach ($n in 1, 5, 10) {
        $dir = Join-Path $Out "N$n`_run$r"
        New-Item -ItemType Directory -Force $dir | Out-Null
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = "$Bin\server.exe"
        $psi.Arguments = "--port $Port --quiet --data `"$dir\data`" --logs `"$dir\logs`""
        $psi.WorkingDirectory = $Root
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardInput = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
        $srv = [Diagnostics.Process]::Start($psi)
        $srvOut = $srv.StandardOutput.ReadToEndAsync(); $srvErr = $srv.StandardError.ReadToEndAsync()

        $line = & "$Bin\client.exe" --port $Port --bench $n --count $Count --wait-server 5000 --out $csv
        $code = $LASTEXITCODE
        Write-Host "[run $r] $line (код $code)"
        $line | Set-Content "$dir\client.txt" -Encoding UTF8

        $srv.StandardInput.WriteLine('quit')
        if (-not $srv.WaitForExit(15000)) { $srv.Kill() }
        ($srvOut.Result + $srvErr.Result) | Set-Content "$dir\server.log" -Encoding UTF8
    }
}

# Середні значення за повторами для таблиці 19.
$rows = Import-Csv $csv
$inv = [Globalization.CultureInfo]::InvariantCulture
$summary = foreach ($g in ($rows | Group-Object N | Sort-Object { [int]$_.Name })) {
    $avg = { param($f) ($g.Group | ForEach-Object { [double]::Parse($_.$f, $inv) } | Measure-Object -Average).Average }
    [pscustomobject]@{
        N              = [int]$g.Name
        runs           = $g.Count
        S              = [int](& $avg 'S')
        E              = [int](& $avg 'E')
        T_s            = [math]::Round((& $avg 'T_s'), 4)
        rtt_avg_ms     = [math]::Round((& $avg 'rtt_avg_ms'), 3)
        rtt_max_ms     = [math]::Round((& $avg 'rtt_max_ms'), 3)
        throughput_rps = [math]::Round((& $avg 'throughput_rps'), 1)
        cpu_ms         = [math]::Round((& $avg 'cpu_ms'), 1)
        cpu_mcycles    = [math]::Round((& $avg 'cpu_mcycles'), 2)
        ram_kb         = [math]::Round((& $avg 'ram_kb'))
    }
}
$summary | Export-Csv "$Out\summary.csv" -NoTypeInformation -Encoding UTF8
Write-Host ''
Write-Host "Усі запуски: $csv"
$rows | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
Write-Host "Середнє за повторами: $Out\summary.csv"
$summary | Format-Table -AutoSize | Out-String -Width 200 | Write-Host

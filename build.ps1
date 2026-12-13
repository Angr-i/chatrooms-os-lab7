# Збирання ChatRooms компілятором g++ (MSYS2 UCRT64) без make: Release, -O2.
# Запуск: powershell -ExecutionPolicy Bypass -File build.ps1
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
New-Item -ItemType Directory -Force build | Out-Null

$flags = @('-std=c++17', '-O2', '-Wall', '-Wextra', '-D_WIN32_WINNT=0x0A00')
$common = @('src/common/protocol.cpp', 'src/common/net.cpp', 'src/common/journal.cpp')
$libs = @('-lws2_32', '-lpsapi', '-static')

$targets = @{
    'history' = @('src/history/history.cpp')
    'server'  = @('src/server/server.cpp', 'src/server/helper_link.cpp')
    'client'  = @('src/client/client.cpp', 'src/client/connection.cpp', 'src/client/bench.cpp')
}
foreach ($name in 'history', 'server', 'client') {
    $out = "build/$name.exe"
    Write-Host "g++ -> $out"
    & g++ @flags @($targets[$name]) @common -o $out @libs
    if ($LASTEXITCODE -ne 0) { throw "помилка збирання $name" }
}
Write-Host "Готово: build/server.exe, build/client.exe, build/history.exe"

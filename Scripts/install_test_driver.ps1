#Requires -RunAsAdministrator
# Устанавливает и запускает тестовый драйвер KfTestDriver.sys из папки этого скрипта.
# Запускать на ВМ (тестовый режим подписи включён), в PowerShell от администратора:
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\install_test_driver.ps1

$ErrorActionPreference = 'Stop'
$name = 'KfTestDriver'
$src  = Join-Path $PSScriptRoot 'KfTestDriver.sys'
$dst  = Join-Path $env:SystemRoot 'System32\drivers\KfTestDriver.sys'

# sc.exe с ограничением времени: остановка драйвера, который держит отладчик
# (стоит на точке останова), иначе ждёт бесконечно.
function Invoke-Sc([string]$arguments, [int]$timeoutSec = 15) {
    $p = Start-Process sc.exe -ArgumentList $arguments -NoNewWindow -PassThru
    if (-not $p.WaitForExit($timeoutSec * 1000)) {
        $p.Kill()
        return $null
    }
    return $p.ExitCode
}

if (-not (Test-Path $src)) {
    Write-Host "Не найден $src" -ForegroundColor Red
    exit 1
}

$svc = Get-Service $name -ErrorAction SilentlyContinue
if ($svc) {
    if ($svc.Status -eq 'StartPending') {
        Write-Host 'Драйвер ещё запускается (завис в DriverEntry) — скорее всего стоит на точке останова в отладчике.' -ForegroundColor Red
        Write-Host 'Продолжите выполнение в отладчике (F9) и запустите скрипт снова.' -ForegroundColor Red
        exit 1
    }

    Write-Host 'Драйвер уже установлен — переустанавливаю...'
    if ($svc.Status -ne 'Stopped') {
        if ($null -eq (Invoke-Sc "stop $name")) {
            Write-Host 'Драйвер не выгружается за 15 секунд — скорее всего стоит на точке останова в отладчике.' -ForegroundColor Red
            Write-Host 'Продолжите выполнение (F9) или снимите точки останова и запустите скрипт снова.' -ForegroundColor Red
            exit 1
        }
    }
    Invoke-Sc "delete $name" | Out-Null

    for ($i = 0; $i -lt 20 -and (Get-Service $name -ErrorAction SilentlyContinue); $i++) {
        Start-Sleep -Milliseconds 500
    }
    if (Get-Service $name -ErrorAction SilentlyContinue) {
        Write-Host 'Старая служба ещё не удалена — закройте программы, которые её держат, или перезагрузите ВМ.' -ForegroundColor Red
        exit 1
    }
}

# Копия в System32\drivers: путь без пробелов и кириллицы, служба его точно найдёт.
Copy-Item $src $dst -Force

$code = Invoke-Sc "create $name type= kernel start= demand binPath= System32\drivers\KfTestDriver.sys"
if ($code -ne 0) {
    Write-Host "Не удалось создать службу (код $code)." -ForegroundColor Red
    exit 1
}

$code = Invoke-Sc "start $name"
switch ($code) {
    0       { Write-Host 'KfTestDriver установлен и запущен.' -ForegroundColor Green }
    577     { Write-Host 'Windows не принимает подпись: включите тестовый режим (bcdedit /set testsigning on) и перезагрузите ВМ.' -ForegroundColor Red; exit 1 }
    $null   { Write-Host 'Запуск не завершился за 15 секунд — драйвер, видимо, остановлен отладчиком в DriverEntry.' -ForegroundColor Yellow; exit 1 }
    default { Write-Host "Служба создана, но не запустилась (код $code)." -ForegroundColor Red; exit 1 }
}

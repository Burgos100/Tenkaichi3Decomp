# Runs this checkout's last build in RPCS3, unattended, and sums up what happened. One run at a time on the PC.
#   pwsh port/ps3/dev/run.ps1 -Rpcs3 E:\Emuladores\RPCS3 [-Seconds 90] [-Title BT3P00001]
# What the game does is set in USRDIR\bt3_settings.txt (test_autopilot, test_menu_auto, test_exit_after...).
param([Parameter(Mandatory)][string]$Rpcs3, [int]$Seconds = 90, [string]$Title = 'BT3P00001')
$ErrorActionPreference = 'Stop'
$usr = "$Rpcs3\dev_hdd0\game\$Title\USRDIR"
$build = (Resolve-Path "$PSScriptRoot\..\..\build\ps3").Path
if (-not (Test-Path "$usr\bt3_settings.txt")) { "no hay juego de prueba en $usr"; exit 2 }
if (Get-Process rpcs3 -ErrorAction SilentlyContinue) { 'ya hay un RPCS3 abierto: no se toca'; exit 3 }
Remove-Item "$usr\frame_*.bmp", "$usr\bootlog.txt", "$usr\bt3log.txt", "$usr\bt3trace.txt" -ErrorAction SilentlyContinue
Copy-Item "$build\EBOOT.BIN", "$build\EBOOT.BIN.dat" $usr -Force
$p = Start-Process "$Rpcs3\rpcs3.exe" -ArgumentList '--no-gui', "`"$usr\EBOOT.BIN`"" -WorkingDirectory $Rpcs3 -PassThru
$t = [Diagnostics.Stopwatch]::StartNew(); $boot = 0
# the time counts from the game's start: RPCS3 first translates a new build, for minutes on a busy PC
while (-not $p.HasExited -and $t.Elapsed.TotalSeconds -lt $(if ($boot) { $boot + $Seconds } else { 400 })) {
    Start-Sleep 1
    if (-not $boot -and (Test-Path "$usr\bootlog.txt")) { $boot = [int]$t.Elapsed.TotalSeconds }
}
"arranque=${boot}s total=$([int]$t.Elapsed.TotalSeconds)s salio_solo=$($p.HasExited) codigo=$(if ($p.HasExited) { '0x{0:X}' -f $p.ExitCode })"
if (-not $p.HasExited) { [void]$p.CloseMainWindow(); if (-not $p.WaitForExit(8000)) { Stop-Process -Id $p.Id; $p.WaitForExit() } }
# the logs can only be read once RPCS3 has closed them
Get-Content "$Rpcs3\log\RPCS3.log" | Where-Object { $_.StartsWith([char]0xB7 + 'F') } | Select-Object -First 3
if (Test-Path "$usr\bt3log.txt") {
    '-- avisos'; Select-String "$usr\bt3log.txt" -Pattern 'not converted|broken|no memory|STUB' | Select-Object -Last 15 | ForEach-Object Line
    '-- final';  Get-Content "$usr\bt3log.txt" -Tail 12
}
"capturas: $((Get-ChildItem "$usr\frame_*.bmp" -ErrorAction SilentlyContinue).Count)"

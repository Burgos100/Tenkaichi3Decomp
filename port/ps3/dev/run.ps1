# Runs this checkout's last build in RPCS3, unattended, and sums up what happened. One run at a time on the PC.
#   pwsh port/ps3/dev/run.ps1 -Rpcs3 E:\Emuladores\RPCS3 [-Seconds 90] [-Set test_draw_every=120,rsx3d=0] [-Title BT3P00001]
# Waits up to 15 minutes for its turn. Logs and pictures are left in port/build/run.
# What the game does is set in USRDIR\bt3_settings.txt (test_autopilot, test_menu_auto, test_exit_after...);
# -Set changes some of it for this run only. -Config: an RPCS3 configuration file to use in place of the user's.
param([Parameter(Mandatory)][string]$Rpcs3, [int]$Seconds = 90, [string[]]$Set = @(), [string]$Config, [string]$Title = 'BT3P00001')
$ErrorActionPreference = 'Stop'
$usr = "$Rpcs3\dev_hdd0\game\$Title\USRDIR"
$build = (Resolve-Path "$PSScriptRoot\..\..\build\ps3").Path
if (-not (Test-Path "$usr\bt3_settings.txt")) { "no hay juego de prueba en $usr"; exit 2 }
# held to the end: the settings and the logs are this run's alone
$turn = New-Object Threading.Mutex($false, 'Global\bt3-rpcs3')
try { if (-not $turn.WaitOne(900000)) { 'otra prueba no termina: no se toca'; exit 3 } }
catch [Threading.AbandonedMutexException] { } # the run before was killed; the turn is ours all the same
for ($i = 0; Get-Process rpcs3 -ErrorAction SilentlyContinue; $i++) {
    if ($i -ge 300) { 'ya hay un RPCS3 abierto: no se toca'; exit 3 }
    Start-Sleep 3
}
$settings = [IO.File]::ReadAllText("$usr\bt3_settings.txt")
$Set = ($Set -join ',') -split ',(?=\w+=)' -ne '' # (pwsh -File gives one text, -Command a list; a value may hold commas)
if ($Set) {
    $keys = $Set | ForEach-Object { $_.Split('=')[0] }
    [IO.File]::WriteAllLines("$usr\bt3_settings.txt", @($settings -split '\r?\n' | Where-Object { $_ -and $_.Split('=')[0] -notin $keys }) + $Set)
}
Remove-Item "$usr\frame_*.bmp", "$usr\bootlog.txt", "$usr\bt3log.txt", "$usr\bt3trace.txt" -ErrorAction SilentlyContinue
Copy-Item "$build\EBOOT.BIN", "$build\EBOOT.BIN.dat" $usr -Force
$p = Start-Process "$Rpcs3\rpcs3.exe" -ArgumentList (@('--no-gui') + $(if ($Config) { '--config', "`"$Config`"" }) + "`"$usr\EBOOT.BIN`"") -WorkingDirectory $Rpcs3 -PassThru
$t = [Diagnostics.Stopwatch]::StartNew(); $boot = 0
# the time counts from the game's start: RPCS3 first translates a new build, for minutes on a busy PC
while (-not $p.HasExited -and $t.Elapsed.TotalSeconds -lt $(if ($boot) { $boot + $Seconds } else { 400 })) {
    Start-Sleep 1
    if (-not $boot -and (Test-Path "$usr\bootlog.txt")) { $boot = [int]$t.Elapsed.TotalSeconds }
}
"arranque=${boot}s total=$([int]$t.Elapsed.TotalSeconds)s salio_solo=$($p.HasExited) codigo=$(if ($p.HasExited) { '0x{0:X}' -f $p.ExitCode })"
if (-not $p.HasExited) { [void]$p.CloseMainWindow(); if (-not $p.WaitForExit(8000)) { Stop-Process -Id $p.Id; $p.WaitForExit() } }
# the logs can only be read once RPCS3 has closed them
[IO.File]::WriteAllText("$usr\bt3_settings.txt", $settings)
$out = New-Item -ItemType Directory -Force "$build\..\run"
Remove-Item "$out\frame_*.bmp", "$out\*.txt" -ErrorAction SilentlyContinue
Copy-Item "$usr\frame_*.bmp", "$usr\bt3log.txt" $out -ErrorAction SilentlyContinue
Get-Content "$Rpcs3\log\RPCS3.log" | Where-Object { $_.StartsWith([char]0xB7 + 'F') } | Select-Object -First 3
if (Test-Path "$usr\bt3log.txt") {
    '-- avisos'; Select-String "$usr\bt3log.txt" -Pattern 'not converted|broken|no memory|STUB' | Select-Object -Last 15 | ForEach-Object Line
    '-- final';  Get-Content "$usr\bt3log.txt" -Tail 12
}
"capturas: $((Get-ChildItem "$usr\frame_*.bmp" -ErrorAction SilentlyContinue).Count)"
$turn.ReleaseMutex()

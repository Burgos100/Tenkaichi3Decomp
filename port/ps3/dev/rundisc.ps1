# Runs the game folder for a console (port/ps3/dev/build.sh usb) in RPCS3 as webMAN MOD would: as a disc, /dev_bdvd.
#   pwsh port/ps3/dev/rundisc.ps1 -Rpcs3 E:\Emuladores\RPCS3 [-Seconds 90] [-Set test_autopilot=1] [-Config file.yml] [-Pads file] [-NoUsb]
# The disc's data is the installed test game's (-Title), linked, not copied. What the game leaves is in port/build/rundisc:
# BT3_REGISTRO, and whether it changed its own folder. The installed game, the saves and RPCS3's list of games are as before.
# -NoUsb: BT3_REGISTRO is made a file on the USB drive, so that it cannot be written there.
param([Parameter(Mandatory)][string]$Rpcs3, [int]$Seconds = 90, [string[]]$Set = @(), [string]$Config, [string]$Pads,
      [string]$Title = 'BT3P00001', [switch]$NoUsb)
$ErrorActionPreference = 'Stop'
$build = (Resolve-Path "$PSScriptRoot\..\..\build").Path
$data = "$Rpcs3\dev_hdd0\game\$Title\USRDIR\bt3-usa"
$out = "$build\rundisc"; $game = "$out\GAMES\BT3"; $usr = "$game\PS3_GAME\USRDIR"; $link = "$usr\bt3-usa"
$own = "$Rpcs3\dev_usb000\BT3_REGISTRO", "$Rpcs3\dev_hdd0\BT3_REGISTRO"
$list = "$Rpcs3\config\games.yml"; $save = "$Rpcs3\dev_hdd0\home\00000001\savedata\BASLUS21678DBZT3"
if (-not (Test-Path "$data\DATA")) { "no estan los datos del disco en $data"; exit 2 }
function Get-Files($folder) { Get-ChildItem $folder -Recurse -File | ForEach-Object { "$($_.FullName) $($_.Length) $($_.LastWriteTimeUtc.Ticks)" } }

$turn = New-Object Threading.Mutex($false, 'Global\bt3-rpcs3') # as in run.ps1: one run at a time on the PC
try { if (-not $turn.WaitOne(900000)) { 'otra prueba no termina: no se toca'; exit 3 } }
catch [Threading.AbandonedMutexException] { }
for ($i = 0; Get-Process rpcs3 -ErrorAction SilentlyContinue; $i++) {
    if ($i -ge 300) { 'ya hay un RPCS3 abierto: no se toca'; exit 3 }
    Start-Sleep 3
}
if ($own | Where-Object { Test-Path $_ }) { "ya existe un BT3_REGISTRO en RPCS3: no se toca"; exit 3 }
if (Test-Path $link) { [IO.Directory]::Delete($link) } # (the link alone: a run cut short left it)
Remove-Item $out -Recurse -Force -ErrorAction SilentlyContinue
[void](New-Item -ItemType Directory -Force $out)
Copy-Item "$build\ps3\usb\GAMES" $out -Recurse
$Set = ($Set -join ',') -split ',(?=\w+=)' -ne ''
if ($Set) { Add-Content "$usr\bt3_settings.txt" $Set }
if ($Pads) { Copy-Item $Pads "$usr\test_pads.txt" }
Copy-Item $list "$out\games.yml"
if (Test-Path $save) { Copy-Item $save "$out\save" -Recurse }
try {
    [void](New-Item -ItemType Junction $link -Target $data)
    if ($NoUsb) { [void](New-Item -ItemType File $own[0]) }
    $before = Get-Files $game
    $p = Start-Process "$Rpcs3\rpcs3.exe" -ArgumentList (@('--no-gui') + $(if ($Config) { '--config', "`"$Config`"" }) + "`"$usr\EBOOT.BIN`"") -WorkingDirectory $Rpcs3 -PassThru
    $t = [Diagnostics.Stopwatch]::StartNew(); $boot = 0
    while (-not $p.HasExited -and $t.Elapsed.TotalSeconds -lt $(if ($boot) { $boot + $Seconds } else { 400 })) {
        Start-Sleep 1
        if (-not $boot -and ($own | Where-Object { Test-Path "$_\registro_*.txt" })) { $boot = [int]$t.Elapsed.TotalSeconds }
    }
    "arranque=${boot}s total=$([int]$t.Elapsed.TotalSeconds)s salio_solo=$($p.HasExited) codigo=$(if ($p.HasExited) { '0x{0:X}' -f $p.ExitCode })"
    if (-not $p.HasExited) { [void]$p.CloseMainWindow(); if (-not $p.WaitForExit(8000)) { Stop-Process -Id $p.Id; $p.WaitForExit() } }
    $changed = Compare-Object @($before) @(Get-Files $game)
    "carpeta del juego: $(if ($changed) { 'CAMBIADA'; $changed | Out-String } else { 'sin cambios' })"
    if (Test-Path $save) { Copy-Item $save "$out\save_after" -Recurse }
} finally {
    if (Test-Path $link) { [IO.Directory]::Delete($link) }
    foreach ($folder in $own) {
        if (Test-Path $folder -PathType Container) { "escrito en $folder"; Move-Item $folder "$out\$(Split-Path (Split-Path $folder) -Leaf)" }
        elseif (Test-Path $folder) { Remove-Item $folder }
    }
    Copy-Item "$out\games.yml" $list -Force
    Remove-Item $save -Recurse -Force -ErrorAction SilentlyContinue
    if (Test-Path "$out\save") { Copy-Item "$out\save" $save -Recurse }
}
Copy-Item "$Rpcs3\log\RPCS3.log" $out
Get-Content "$out\RPCS3.log" | Where-Object { $_.StartsWith([char]0xB7 + 'F') } | Select-Object -First 3
Get-ChildItem "$out\dev_*\registro_*.txt" | ForEach-Object { "-- $($_.Name)"; Get-Content $_ }
"capturas: $((Get-ChildItem "$out\dev_*\frame_*.bmp" -ErrorAction SilentlyContinue).Count)"
$turn.ReleaseMutex()

param($Scenario, $Leave, $Builds)
$ErrorActionPreference = 'Continue'
New-Item -ItemType Directory out -Force | Out-Null
$root = $PWD.Path
$guest = "$root\tools\egla937\guest.nro"
function Run($name, $build, $arguments, $envs = @{}) {
  $dir = "$root\out\$name"; New-Item -ItemType Directory $dir -Force | Out-Null
  $user = "$root\packs\pack-$build\user"; Remove-Item $user -Recurse -Force -ErrorAction SilentlyContinue; New-Item -ItemType Directory $user -Force | Out-Null
  Push-Location $dir
  foreach ($k in $envs.Keys) { Set-Item "env:$k" $envs[$k] }
  $out = & "$root\packs\pack-$build\commit_guest.exe" $guest @arguments 2>&1
  $code = $LASTEXITCODE
  foreach ($k in $envs.Keys) { Remove-Item "env:$k" }
  Pop-Location
  $out | Out-File "$dir\output.txt" -Encoding utf8
  Copy-Item "$user\log\*.txt" $dir -ErrorAction SilentlyContinue
  Write-Host "--- $name (exit $code)"
  $out | Select-String 'RESULT' | ForEach-Object { Write-Host $_ }
  Get-ChildItem $dir -Recurse -Include *.txt | Get-Content -Encoding UTF8 | Select-String 'commit|Host fault|out of memory|Not enough|Failed to allocate|fastmem|reserves' | Select-Object -First 25 | ForEach-Object { Write-Host "    $_" }
}
function Hog($leave) {
  Remove-Item hog.ready -ErrorAction SilentlyContinue
  $p = Start-Process "$root\bench.exe" -ArgumentList 'hog', $leave -PassThru -NoNewWindow
  foreach ($i in 1..120) { if (Test-Path hog.ready) { break }; Start-Sleep 1 }
  $p
}

. "$root\tools\egla937\common.ps1"
$builds = $Builds -split ','
Write-Host "===== $Scenario, $Leave MiB left, $Builds"
if ($Scenario -eq 'normal') { foreach ($b in $builds) { Run "big-$b" $b @(3, 4, 256, 16, 2) } }
if ($Scenario -eq 'steps') { foreach ($b in $builds) { $hog = Hog $Leave; Run "low$Leave-steps-$b" $b @(3, 4, 256, 16, 1); Stop-Process $hog; Start-Sleep 2 } }
if ($Scenario -eq 'once') { foreach ($b in $builds) { $hog = Hog $Leave; Run "low$Leave-once-$b" $b @(2, 4, 4096, 1, 1); Stop-Process $hog; Start-Sleep 2 } }
if ($Scenario -eq 'app') { foreach ($b in $builds) {
  $folder = "$root\packs\pack-$b"
  Remove-Item "$folder\user" -Recurse -Force -ErrorAction SilentlyContinue
  New-Item -ItemType Directory "$folder\user\config" -Force | Out-Null
  Set-Content "$folder\user\config\qt-config.ini" "[UI]`nfirstStart\default=false`nfirstStart=false`nautomatic_reports\default=false`nautomatic_reports=false`nautomatic_reports_asked\default=false`nautomatic_reports_asked=true`n`n[Renderer]`nbackend\use_global=true`nbackend\default=false`nbackend=2`n`n[Core]`nmemory_layout_mode\use_global=true`nmemory_layout_mode\default=false`nmemory_layout_mode=0`n`n[Audio]`noutput_engine\default=false`noutput_engine=null"
  $hog = Hog $Leave
  $p = Start-Process "$folder\lichii.exe" -ArgumentList "`"$root\tools\egla937\frozen.nro`"" -WorkingDirectory $folder -PassThru
  foreach ($t in 1..5) { Start-Sleep 12; Shot "app-$b-$($t * 12)s"; Write-Host "app $b $($t * 12)s: running $(-not $p.HasExited)" }
  Dump
  Stop-Process $p -Force -ErrorAction SilentlyContinue; Stop-Process $hog; Start-Sleep 2
  New-Item -ItemType Directory "out\app-$b" -Force | Out-Null
  Copy-Item "$folder\user\log\*.txt" "out\app-$b" -ErrorAction SilentlyContinue
  Get-Content "$folder\user\log\eden_log.txt" -Encoding UTF8 -ErrorAction SilentlyContinue | Select-String 'HW_Memory|HW.Memory|Kernel|out of memory|Failed' | Select-Object -Last 25 | ForEach-Object { Write-Host "    $_" }
} }
exit 0

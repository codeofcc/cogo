# run_matrix_win.ps1 - run the full cogo test set on the Windows x64 box
# for one toolchain: msvc | mingw | zig.
# Writes matrix_<mode>.txt (one line per target) plus per-target logs.
# usage: powershell -NoProfile -ExecutionPolicy Bypass -File scripts\run_matrix_win.ps1 -Compiler msvc
param([string]$Compiler = 'msvc')
$ErrorActionPreference = 'SilentlyContinue'
Set-Location (Split-Path -Parent $PSScriptRoot)

$targets = @('unit_sched','unit_chan','unit_sync','unit_timer','unit_netio',
             'unit_boundary','integ_core','stress_writable',
             'smoke_context','smoke_sched','smoke_sync','smoke_chan',
             'smoke_spsc','smoke_timer','smoke_netio')
$outf = "matrix_$Compiler.txt"
if (Test-Path $outf) { Remove-Item $outf }
$res = @()
$res | Out-File -Encoding ascii $outf

foreach ($t in $targets) {
  $exe = "${t}_$Compiler.exe"
  $note = 'cached'
  if ($Compiler -ne 'zig') {
    foreach ($f in @("b_${t}.log","o_${t}.txt","e_${t}.txt")) {
      if (Test-Path $f) { Remove-Item $f }
    }
    if (Test-Path $exe) { Remove-Item $exe }
    $bat = "scripts\${Compiler}_x64.bat"
    cmd /c "$bat $t > b_$t.log 2>&1"
    if ($LASTEXITCODE -ne 0) {
      $res += "$t BUILD_FAIL rc=$LASTEXITCODE"
      $res | Out-File -Encoding ascii $outf
      continue
    }
    $note = 'built'
  }
  if (-not (Test-Path $exe)) {
    $res += "$t MISSING_EXE"
    $res | Out-File -Encoding ascii $outf
    continue
  }
  $o = "o_${t}.txt"
  $e = "e_${t}.txt"
  foreach ($f in @($o, $e)) { if (Test-Path $f) { Remove-Item $f } }
  $p = Start-Process -FilePath (Join-Path (Get-Location) $exe) -NoNewWindow -PassThru `
       -RedirectStandardOutput $o -RedirectStandardError $e
  $null = $p.Handle   # PS 5.1: cache handle now or ExitCode reads empty after exit
  if (-not $p.WaitForExit(120000)) {
    try { $p.Kill() } catch {}
    $res += "$t TIMEOUT_120s [$note]"
  } else {
    $p.Refresh()
    $txt = ''
    if (Test-Path $o) { $txt = Get-Content $o -Raw }
    $lines = @($txt -split "`r?`n")
    $hit = @($lines | Where-Object { $_ -match 'TEST RESULT' })
    if ($hit.Count -eq 0) { $hit = @($lines | Where-Object { $_ -match 'ALL PASSED|FAILED' }) }
    if ($hit.Count -gt 0) { $sum = $hit[$hit.Count - 1] } else {
      $ne = @($lines | Where-Object { $_.Trim() -ne '' })
      if ($ne.Count -gt 0) { $sum = 'TAIL: ' + $ne[$ne.Count - 1] } else { $sum = 'NO_OUTPUT' }
    }
    $res += "$t rc=$($p.ExitCode) [$note] $sum"
  }
  $res | Out-File -Encoding ascii $outf
}
$res | Out-File -Encoding ascii $outf
"MATRIX DONE $Compiler lines=$($res.Count)"

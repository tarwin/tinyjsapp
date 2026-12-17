# relaunch.ps1 [-Times 5]  — start the rig, close main with its close button,
# start it again the moment the launcher process is gone; each run must reach
# its page (NAV main finish) with no environment error in the log.
param([int]$Times = 5, [string]$Scratch = $env:RIG_SCRATCH)
if (-not $Scratch) { $Scratch = $env:TEMP }
Add-Type -Namespace WR -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
'@
for ($n = 1; $n -le $Times; $n++) {
  $name = "relaunch$n"
  & "$PSScriptRoot\start.ps1" $name | Out-Null
  $lp = Get-Process launcher-win -ErrorAction SilentlyContinue
  $out = Get-Content "$Scratch\$name.out" -Raw -ErrorAction SilentlyContinue
  $err = Get-Content "$Scratch\$name.err" -Raw -ErrorAction SilentlyContinue
  $ok = $out -match 'RIG \d+ NAV main finish'
  $envErr = ($out + $err) -match '(?i)environment|0x8007|failed to create'
  "run {0}: launcher {1}; page loaded {2}; environment error {3}" -f $n, ($lp.Id -join ','), $ok, $envErr
  if ($envErr) { ($out + $err) -split "`n" | Select-String '(?i)environment|0x8007|failed' | Select-Object -First 3 }
  if (-not $lp) { break }
  [void][WR.U]::PostMessage($lp[0].MainWindowHandle, 0x0112, [IntPtr]0xF060, [IntPtr]::Zero)
  $lp[0].WaitForExit(5000) | Out-Null
  # wait for the tinyjs (tjs) parent too, or the next start races its exit
  Start-Sleep -Milliseconds 100
}
$left = @(Get-CimInstance Win32_Process -Filter "Name='msedgewebview2.exe'" | Where-Object { $_.CommandLine -match 'wv2rig' })
"profile processes left at the end: $($left.Count)"

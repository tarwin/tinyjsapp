# quitwatch.ps1 <app-id> [-Close <hwnd>] [-Action '<powershell>']
# Snapshots the app's launcher + WebView2 pids, optionally posts SC_CLOSE to
# <hwnd>, then every 50ms for 5s reports when the window went invisible, the
# launcher exited and the last WebView2 process exited (ms after start).
# -Action runs after the snapshot (e.g. a tray pick); times count from its end.
param([string]$AppId, [long]$Close = 0, [string]$Action = '')
Add-Type -Namespace WQ -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
'@
$wv = @(Get-CimInstance Win32_Process -Filter "Name='msedgewebview2.exe'" |
  Where-Object { $_.CommandLine -match [regex]::Escape($AppId) } | ForEach-Object { [int]$_.ProcessId })
$launchers = @(Get-Process launcher-win, launcher -ErrorAction SilentlyContinue | ForEach-Object Id)
"watching launcher(s) $($launchers -join ',') and $($wv.Count) WebView2 pids: $($wv -join ',')"
if ($Action) { Invoke-Expression $Action }
$sw = [Diagnostics.Stopwatch]::StartNew()
if ($Close) { [void][WQ.U]::PostMessage([IntPtr]$Close, 0x0112, [IntPtr]0xF060, [IntPtr]::Zero) }
$hid = $null; $lx = $null; $wx = $null
while ($sw.ElapsedMilliseconds -lt 5000) {
  $ms = $sw.ElapsedMilliseconds
  if ($Close -and -not $hid -and -not [WQ.U]::IsWindowVisible([IntPtr]$Close)) { $hid = $ms }
  if (-not $lx -and -not (Get-Process -Id $launchers -ErrorAction SilentlyContinue)) { $lx = $ms }
  if (-not $wx -and (-not $wv.Count -or -not (Get-Process -Id $wv -ErrorAction SilentlyContinue))) { $wx = $ms }
  if ($lx -and $wx -and ($hid -or -not $Close)) { break }
  Start-Sleep -Milliseconds 50
}
"window hidden: $hid ms; launcher gone: $lx ms; last WebView2 gone: $wx ms"
$left = @(Get-CimInstance Win32_Process -Filter "Name='msedgewebview2.exe'" |
  Where-Object { $_.CommandLine -match [regex]::Escape($AppId) })
"profile processes left: $($left.Count)"

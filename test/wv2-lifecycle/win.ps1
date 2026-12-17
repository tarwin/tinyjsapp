# win.ps1 <verb> [args]  — Win32 pokes for the rig, no injected input.
#   list <pid>                top-level windows of a process (hwnd, visible, iconic, title)
#   minimize|restore|close <hwnd>   WM_SYSCOMMAND SC_MINIMIZE / SC_RESTORE / SC_CLOSE
#                             (what the caption buttons send)
#   wv2 <app-id>              msedgewebview2.exe processes of that profile, with --type
#   cpu <pid> [sec]           CPU seconds that process burned over `sec` (default 5)
param([string]$Verb, [string]$A1, [string]$A2)
Add-Type -Namespace W -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
public delegate bool EnumProc(IntPtr h, IntPtr l);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
[DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
[DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, System.Text.StringBuilder s, int n);
[DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h, System.Text.StringBuilder s, int n);
[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
'@
switch ($Verb) {
  'list' {
    $script:want = [uint32]$A1; $script:rows = @()
    $cb = [W.U+EnumProc]{ param($h, $l)
      $p = 0; [void][W.U]::GetWindowThreadProcessId($h, [ref]$p)
      if ($p -eq $script:want) {
        $t = New-Object System.Text.StringBuilder 256; [void][W.U]::GetWindowText($h, $t, 256)
        $c = New-Object System.Text.StringBuilder 256; [void][W.U]::GetClassName($h, $c, 256)
        if ($t.Length -gt 0) {
          $script:rows += "{0} vis={1} icon={2} class={3} title={4}" -f $h, [W.U]::IsWindowVisible($h), [W.U]::IsIconic($h), $c, $t
        }
      }
      $true }
    [void][W.U]::EnumWindows($cb, [IntPtr]::Zero)
    $script:rows
  }
  { $_ -in 'minimize','restore','close' } {
    $sc = @{ minimize = 0xF020; restore = 0xF120; close = 0xF060 }[$Verb]
    [void][W.U]::PostMessage([IntPtr][long]$A1, 0x0112, [IntPtr]$sc, [IntPtr]::Zero)
  }
  'wv2' {
    Get-CimInstance Win32_Process -Filter "Name='msedgewebview2.exe'" |
      Where-Object { $_.CommandLine -match [regex]::Escape($A1) } |
      ForEach-Object {
        $type = if ($_.CommandLine -match '--type=(\S+)') { $Matches[1] } else { 'BROWSER' }
        $sub = if ($_.CommandLine -match '--utility-sub-type=(\S+)') { $Matches[1] } else { '' }
        "{0} {1} {2}" -f $_.ProcessId, $type, $sub
      }
  }
  'cpu' {
    $sec = if ($A2) { [double]$A2 } else { 5 }
    $p = Get-Process -Id ([int]$A1)
    $c0 = $p.TotalProcessorTime.TotalSeconds
    Start-Sleep -Milliseconds ([int]($sec * 1000))
    $p.Refresh()
    "{0:N2} cpu-s over {1}s" -f ($p.TotalProcessorTime.TotalSeconds - $c0), $sec
  }
}

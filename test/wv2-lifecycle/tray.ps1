# tray.ps1 <launcher-pid> <item-index>  — opens the launcher's tray menu the way
# the shell does (WM_APP+2 to its TinyjsHost window, lParam WM_RBUTTONUP), then
# picks item <item-index> (0-based) by posting WM_KEYDOWN to the launcher's OWN
# visible #32768 menu window. Never SendInput: the menu has no foreground, so
# injected keys would land in whatever app does.
param([int]$LauncherPid, [int]$Index)
Add-Type -Namespace WT -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
public delegate bool EnumProc(IntPtr h, IntPtr l);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
[DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h, System.Text.StringBuilder s, int n);
[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
'@
function Find-Win([string]$cls, [bool]$visible) {
  $script:found = [IntPtr]::Zero
  $cb = [WT.U+EnumProc]{ param($h, $l)
    $p = [uint32]0; [void][WT.U]::GetWindowThreadProcessId($h, [ref]$p)
    if ($p -eq $LauncherPid) {
      $c = New-Object System.Text.StringBuilder 64; [void][WT.U]::GetClassName($h, $c, 64)
      if ($c.ToString() -eq $cls -and (-not $visible -or [WT.U]::IsWindowVisible($h))) { $script:found = $h; return $false }
    }
    $true }
  [void][WT.U]::EnumWindows($cb, [IntPtr]::Zero)
  $script:found
}
$host_ = Find-Win 'TinyjsHost' $false
# a windowed app's tray host is main itself (class webview)
if ($host_ -eq [IntPtr]::Zero) { $host_ = Find-Win 'webview' $false }
[void][WT.U]::PostMessage($host_, 0x8002, [IntPtr]1, [IntPtr]0x205)
$menu = [IntPtr]::Zero
for ($i = 0; $i -lt 40 -and $menu -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 50; $menu = Find-Win '#32768' $true }
if ($menu -eq [IntPtr]::Zero) { 'no visible tray menu'; exit 1 }
for ($i = 0; $i -le $Index; $i++) { [void][WT.U]::PostMessage($menu, 0x100, [IntPtr]0x28, [IntPtr]0); Start-Sleep -Milliseconds 60 }
[void][WT.U]::PostMessage($menu, 0x100, [IntPtr]0x0D, [IntPtr]0)
"picked item $Index from menu $menu"

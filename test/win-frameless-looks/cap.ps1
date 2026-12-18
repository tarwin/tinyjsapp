# Screen-capture helper for the frameless-looks rig (#130), called by the
# app's backend through `launcher --run` (no console window):
#   powershell -File cap.ps1 <cmd> <title> <out> [ms]
#   shot  <title> <out.png>        visible bounds + 24px margin; <out>.json
#                                  gets the bounds and GWL_STYLE
#   strip <title> <out.json> <ms>  sample the top rows for <ms>; count the
#                                  frames that aren't page colour
#   strip-bottom <title> <out.json> <ms>  the same for the bottom rows
# Pixels come from the screen (DWM-composited), never PrintWindow.
# No taskbar clicks: Windows 11 taskbar buttons offer only ScrollItem over
# UIA, so a click means moving the user's real mouse. Read WS_MINIMIZEBOX
# from `shot` instead (the taskbar won't minimize a window without it).
param([string]$cmd, [string]$title, [string]$out, [int]$ms = 3000)
$ErrorActionPreference = 'Stop'
Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System; using System.Drawing; using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class Cap {
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr c);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowW(string c, string t);
  [DllImport("user32.dll")] public static extern int GetWindowLongW(IntPtr h, int i);
  [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr h);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("dwmapi.dll")] static extern int DwmGetWindowAttribute(IntPtr h, int a, out RECT r, int s);
  public static RECT Bounds(IntPtr h) { RECT r; DwmGetWindowAttribute(h, 9, out r, 16); return r; }
  public static Bitmap Grab(int x, int y, int w, int h) {
    var b = new Bitmap(w, h, PixelFormat.Format32bppArgb);
    using (var g = Graphics.FromImage(b)) g.CopyFromScreen(x, y, 0, 0, new Size(w, h));
    return b;
  }
}
'@
[Cap]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null
$h = [IntPtr]::Zero
for ($i = 0; $i -lt 50 -and $h -eq [IntPtr]::Zero; $i++) {
  $h = [Cap]::FindWindowW([NullString]::Value, $title); if ($h -eq [IntPtr]::Zero) { Start-Sleep -Milliseconds 100 }
}
if ($h -eq [IntPtr]::Zero) { throw "no window titled $title" }
$r = [Cap]::Bounds($h)

if ($cmd -eq 'shot') {
  $m = 24
  $b = [Cap]::Grab($r.L - $m, $r.T - $m, $r.R - $r.L + 2 * $m, $r.B - $r.T + 2 * $m)
  $b.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
  $style = [Cap]::GetWindowLongW($h, -16)
  @{ bounds = @($r.L, $r.T, $r.R, $r.B); style = ('{0:X8}' -f $style)
     minimizeBox = (($style -band 0x20000) -ne 0); maximizeBox = (($style -band 0x10000) -ne 0)
     caption = (($style -band 0xC00000) -eq 0xC00000) } | ConvertTo-Json -Compress | Set-Content "$out.json"
}
elseif ($cmd -eq 'strip' -or $cmd -eq 'strip-bottom') {
  # 6 rows, inset 16px from the left (rounded corners) and short of the #116
  # caption buttons on the right (3 x 46 DIP). They start below main's 1-DIP
  # DWM border, which is translucent and so reads as the desktop behind; a
  # title bar is ~30 DIP and still lands in them.
  $sc = [Cap]::GetDpiForWindow($h) / 96.0
  $w = $r.R - $r.L - 16 - [int](150 * $sc); $x = $r.L + 16; $y = $r.T + [Math]::Ceiling($sc)
  $ref = $null
  if ($cmd -eq 'strip-bottom') {
    # A page that came up short leaves a white band here, which would BE the
    # reference if taken from these rows: use the page colour from the top.
    $ref = ([Cap]::Grab($x + [int]($w / 2), $y + 3, 1, 1)).GetPixel(0, 0)
    $y = $r.B - [Math]::Ceiling($sc) - 6
  }
  $frames = 0; $bad = @(); $saved = $false; $sw = [Diagnostics.Stopwatch]::StartNew()
  while ($sw.ElapsedMilliseconds -lt $ms) {
    $b = [Cap]::Grab($x, $y, $w, 6)
    if (-not $ref) { $ref = $b.GetPixel([int]($w / 2), 3) }
    $off = 0; $n = 0
    for ($yy = 0; $yy -lt 6; $yy++) { for ($xx = 0; $xx -lt $w; $xx += 4) {
      $p = $b.GetPixel($xx, $yy); $n++
      if ([Math]::Abs($p.R - $ref.R) + [Math]::Abs($p.G - $ref.G) + [Math]::Abs($p.B - $ref.B) -gt 60) { $off++ }
    } }
    $frames++
    if ($off / $n -gt 0.2) {
      $bad += @{ t = $sw.ElapsedMilliseconds; frac = [Math]::Round($off / $n, 2) }
      if (-not $saved) { $b.Save("$out.bad.png", [System.Drawing.Imaging.ImageFormat]::Png); $saved = $true }
    }
    $b.Dispose()
  }
  @{ frames = $frames; ms = $ms; ref = "$($ref.R),$($ref.G),$($ref.B)"; bad = $bad.Count
     badAt = @($bad | Select-Object -First 8) } | ConvertTo-Json -Compress -Depth 4 | Set-Content $out
}
else { throw "unknown command $cmd" }

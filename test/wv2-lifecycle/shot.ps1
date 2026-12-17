# shot.ps1 <hwnd> <out.png>  — screen-grab a window's rect (what is really on
# screen, so a black un-composited WebView2 shows up black) and print the
# share of near-black pixels in its client middle.
param([long]$Hwnd, [string]$Out)
Add-Type -AssemblyName System.Drawing
Add-Type -Namespace WS -Name U -MemberDefinition @'
[StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
[DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
'@
[void][WS.U]::SetProcessDPIAware()
$r = New-Object WS.U+RECT
[void][WS.U]::GetWindowRect([IntPtr]$Hwnd, [ref]$r)
$w = $r.R - $r.L; $h = $r.B - $r.T
$bmp = New-Object System.Drawing.Bitmap $w, $h
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($r.L, $r.T, 0, 0, $bmp.Size)
$bmp.Save($Out)
$black = 0; $n = 0
for ($y = [int]($h * 0.3); $y -lt [int]($h * 0.9); $y += 4) {
  for ($x = [int]($w * 0.1); $x -lt [int]($w * 0.9); $x += 4) {
    $c = $bmp.GetPixel($x, $y); $n++
    if ($c.R -lt 16 -and $c.G -lt 16 -and $c.B -lt 16) { $black++ }
  }
}
"{0}x{1} at {2},{3}; near-black {4:P0}" -f $w, $h, $r.L, $r.T, ($black / [Math]::Max($n,1))

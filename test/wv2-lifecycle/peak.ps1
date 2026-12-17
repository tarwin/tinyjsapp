# peak.ps1 [sec]  — the max peak (0..1) of every msedgewebview2.exe audio
# session on the default output over `sec` seconds, sampled every 50ms, from
# Windows' own session meter (IAudioMeterInformation): what really reaches
# the mixer, whatever the page believes it is doing.
param([double]$Sec = 2)
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices; using System.Collections.Generic;
namespace PK {
[ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class MMDeviceEnumerator {}
[Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IMMDeviceEnumerator { int NotImpl1(); int GetDefaultAudioEndpoint(int flow, int role, out IMMDevice dev); }
[Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IMMDevice { int Activate(ref Guid iid, int ctx, IntPtr p, [MarshalAs(UnmanagedType.IUnknown)] out object o); }
[Guid("77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAudioSessionManager2 { int NotImpl1(); int NotImpl2(); int GetSessionEnumerator(out IAudioSessionEnumerator e); }
[Guid("E2F5BB11-0570-40CA-ACDD-3AA01277DEE8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAudioSessionEnumerator { int GetCount(out int n); int GetSession(int i, out IAudioSessionControl2 s); }
[Guid("bfb7ff88-7239-4fc9-8fa2-07c950be9c6d"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAudioSessionControl2 {
  int GetState(out int s); int GetDisplayName(out IntPtr a); int SetDisplayName(string a, ref Guid g);
  int GetIconPath(out IntPtr a); int SetIconPath(string a, ref Guid g); int GetGroupingParam(out Guid g);
  int SetGroupingParam(ref Guid a, ref Guid b); int RegisterAudioSessionNotification(IntPtr a);
  int UnregisterAudioSessionNotification(IntPtr a); int GetSessionIdentifier(out IntPtr a);
  int GetSessionInstanceIdentifier(out IntPtr a); int GetProcessId(out uint pid); }
[Guid("C02216F6-8C67-4B5B-9D00-D008E73E0064"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAudioMeterInformation { int GetPeakValue(out float p); }
public static class Meter {
  // max peak per WebView2 session pid over `ms`, sampled every 50ms
  public static string Peaks(int[] pids, int ms) {
    var en = (IMMDeviceEnumerator)new MMDeviceEnumerator(); IMMDevice dev;
    en.GetDefaultAudioEndpoint(0, 1, out dev);
    var iid = typeof(IAudioSessionManager2).GUID; object o;
    dev.Activate(ref iid, 23, IntPtr.Zero, out o);
    IAudioSessionEnumerator se; ((IAudioSessionManager2)o).GetSessionEnumerator(out se);
    int n; se.GetCount(out n);
    var meters = new List<IAudioMeterInformation>(); var ids = new List<uint>(); var states = new List<int>();
    for (int i = 0; i < n; i++) { IAudioSessionControl2 s; se.GetSession(i, out s);
      uint pid; s.GetProcessId(out pid);
      if (Array.IndexOf(pids, (int)pid) < 0) continue;
      int st; s.GetState(out st);
      meters.Add((IAudioMeterInformation)s); ids.Add(pid); states.Add(st); }
    if (meters.Count == 0) return "no WebView2 audio session";
    var max = new float[meters.Count];
    for (int t = 0; t < ms; t += 50) {
      for (int i = 0; i < meters.Count; i++) { float p; meters[i].GetPeakValue(out p); if (p > max[i]) max[i] = p; }
      System.Threading.Thread.Sleep(50);
    }
    var r = new List<string>();
    for (int i = 0; i < meters.Count; i++) r.Add(String.Format("pid {0} state {1} peak {2:0.0000}", ids[i], states[i] == 1 ? "active" : states[i] == 0 ? "inactive" : "expired", max[i]));
    return String.Join("; ", r);
  }
}}
'@
$wv = [int[]]@(Get-Process msedgewebview2 -ErrorAction SilentlyContinue | ForEach-Object Id)
[PK.Meter]::Peaks($wv, [int]($Sec * 1000))

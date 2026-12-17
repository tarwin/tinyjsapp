# start.ps1 <log-name> [-Agent]  — starts the rig (tinyjs dev) with CDP on 9333,
# stdout/stderr to <scratch>\<log-name>.out/.err, waits for the page.
param([string]$Name, [switch]$Agent, [string]$Scratch = $env:RIG_SCRATCH)
if (-not $Scratch) { $Scratch = $env:TEMP }
$dir = if ($Agent) { "$PSScriptRoot\agent" } else { "$PSScriptRoot\app" }
$env:WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS = '--remote-debugging-port=9333'
# the agent is the same sources with "mainWindow": false (the backend must sit
# inside its project, so it gets a copy)
if ($Agent) { Copy-Item "$PSScriptRoot\app\src" "$dir" -Recurse -Force; $env:RIG_AGENT = '1' } else { Remove-Item Env:RIG_AGENT -ErrorAction SilentlyContinue }
$p = Start-Process -FilePath "$PSScriptRoot\..\..\tinyjs.cmd" -ArgumentList dev -WorkingDirectory $dir `
  -RedirectStandardOutput "$Scratch\$Name.out" -RedirectStandardError "$Scratch\$Name.err" -PassThru -WindowStyle Minimized
$sw = [Diagnostics.Stopwatch]::StartNew()
while ($sw.ElapsedMilliseconds -lt 20000) {
  Start-Sleep -Milliseconds 250
  try { $j = Invoke-RestMethod http://127.0.0.1:9333/json -TimeoutSec 1; if ($j | Where-Object type -eq 'page') { break } } catch {}
}
Start-Sleep -Milliseconds 800
"tinyjs pid $($p.Id); launcher $((Get-Process launcher-win -ErrorAction SilentlyContinue).Id -join ',')"

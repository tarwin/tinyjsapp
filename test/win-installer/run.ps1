# The setup.exe from `tinyjs build --installer`, for real: builds a test app,
# installs it silently, runs it, and uninstalls it. Needs a desktop session on
# Windows. Nothing to click; the app's window shows for a few seconds.
#   powershell -ExecutionPolicy Bypass -File test\win-installer\run.ps1 [-Tinyjs path\to\tinyjs.cmd]
# It installs "Setup Check" for the current user and takes it off again.
param([string]$Tinyjs = (Join-Path $PSScriptRoot '..\..\tinyjs.cmd'))
$ErrorActionPreference = 'Stop'; $ProgressPreference = 'SilentlyContinue'
$Tinyjs = (Resolve-Path $Tinyjs).Path
$id = 'app.tinyjs.test.setupcheck'; $name = 'setupcheck'
$inst = "$env:LOCALAPPDATA\Programs\$name"
$classes = 'HKCU:\Software\Classes'; $run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$un = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\$id"
$lnk = "$env:APPDATA\Microsoft\Windows\Start Menu\Programs\SetupCheck.lnk"
if ((Test-Path $inst) -or (Test-Path $un)) { throw "$inst is already installed; uninstall it first" }
$t = Join-Path $env:TEMP ('tinyjs-setupcheck-' + [IO.Path]::GetRandomFileName()); $a = "$t\app"
$script:failed = 0
function check($what, $ok) { if (-not $ok) { $script:failed++ }; Write-Host ("{0} {1}" -f $(if ($ok) { 'PASS' } else { 'FAIL' }), $what) }
function setup($exe, [string[]]$more = @()) { (Start-Process $exe -ArgumentList (@('/S') + $more) -Wait -PassThru).ExitCode }
# The uninstaller runs from a copy of itself, so it returns before it's done.
function uninstall { $c = setup "$inst\uninstall.exe"; foreach ($n in 1..40) { if (-not (Test-Path $un)) { break }; Start-Sleep -Milliseconds 500 }; $c }
function waitlog($text) { foreach ($n in 1..40) { if ((Test-Path "$t\log.txt") -and (Select-String -Path "$t\log.txt" -SimpleMatch $text -Quiet)) { return $true }; Start-Sleep -Milliseconds 500 }; $false }

try {
  New-Item -ItemType Directory -Force "$a\src\backend", "$a\src\frontend", "$a\resources", "$t\outside" | Out-Null
  Copy-Item (Join-Path $PSScriptRoot '..\..\template\assets\icon.png') "$a\icon.png"
  'one' | Set-Content "$a\resources\one.txt"; 'keep me' | Set-Content "$t\outside\file.txt"
  @"
{ "name": "$name", "title": "Setup & Check", "id": "$id", "version": "1.0.0", "size": "480x320",
  "urlScheme": "tinysetupcheck", "fileExtensions": ["tinysetupcheck"],
  "installer": { "publisher": "tinyjs" } }
"@ | Set-Content "$a\tinyjs.json" -Encoding ASCII
  $odd = "app-files\frontend\$([char]0x65E5)$([char]0xFC).txt"   # letters no one code page has
  'x' | Set-Content "$a\src\frontend\$(Split-Path $odd -Leaf)"
  '<!doctype html><title>x</title><h1>setup check</h1>' | Set-Content "$a\src\frontend\index.html" -Encoding ASCII
  @"
const T = $(($t -replace '\\', '/') | ConvertTo-Json);
export const api = {};
export function init(app) {
  (async () => {
    const login = await app.launchAtLogin.set(true);
    await tjs.writeFile(T + '/log.txt', new TextEncoder().encode('up ' + app.info.version + ' login ' + login));
    setInterval(() => tjs.stat(T + '/quit').then(() => app.quit(), () => {}), 300);
  })();
}
"@ | Set-Content "$a\src\backend\main.js" -Encoding ASCII
  Push-Location $a; & $Tinyjs build --installer | Out-Host; Pop-Location
  $arch = if (Test-Path "$a\dist\$name-1.0.0-arm64-setup.exe") { '-arm64' } else { '' }
  $exe = "$a\dist\$name-1.0.0$arch-setup.exe"; check 'build wrote the setup' (Test-Path $exe)

  check 'silent install' ((setup $exe) -eq 0)
  check 'files are there' ((Test-Path "$inst\$name.exe") -and (Test-Path "$inst\launcher.exe") -and (Test-Path "$inst\app-files\entry.js") -and (Test-Path "$inst\$odd") -and (Test-Path "$inst\resources\one.txt") -and (Test-Path "$inst\uninstall.exe"))
  $u = Get-ItemProperty $un; check 'Windows Settings entry' ($u.DisplayName -eq 'Setup & Check' -and $u.DisplayVersion -eq '1.0.0' -and $u.Publisher -eq 'tinyjs' -and $u.InstallLocation -eq $inst)
  check 'Start menu' (Test-Path $lnk)

  Set-ItemProperty $un DisplayVersion '0.9.0'   # as after an update from 0.9.0
  explorer.exe "$inst\$name.exe"
  check 'the app starts and registers' ((waitlog 'login enabled') -and (Test-Path "$classes\tinysetupcheck"))
  Start-Sleep 2; check 'the app corrects the version in Settings' ((Get-ItemProperty $un).DisplayVersion -eq '1.0.0')
  check 'setup refuses while the app is open' ((setup $exe) -eq 2)
  'x' | Set-Content "$t\quit"; foreach ($n in 1..40) { if (-not (Get-Process $name -EA SilentlyContinue)) { break }; Start-Sleep -Milliseconds 250 }

  cmd /c mklink /J "$inst\resources\link" "$t\outside" | Out-Null
  cmd /c mklink /J "$inst\app-files\link" "$t\outside" | Out-Null; 'old' | Set-Content "$inst\app-files\dropped.js"
  check 'setup over an installed copy' ((setup $exe) -eq 0 -and -not (Test-Path "$inst\resources\link"))
  check '  clears what the older version had' ((Test-Path "$inst\app-files\entry.js") -and -not ((Test-Path "$inst\app-files\link") -or (Test-Path "$inst\app-files\dropped.js")))
  check '  leaves files behind a link alone' (Test-Path "$t\outside\file.txt")
  cmd /c mklink /J "$inst\resources\link" "$t\outside" | Out-Null
  check 'uninstall' ((uninstall) -eq 0 -and -not (Test-Path $inst))
  check '  leaves files behind a link alone' (Test-Path "$t\outside\file.txt")
  check '  leaves no registry entries' (-not ((Test-Path $un) -or (Test-Path "$classes\tinysetupcheck") -or (Test-Path "$classes\tinyjs.$id") -or (Test-Path "$classes\.tinysetupcheck")))
  check '  leaves no login item' (-not ((Get-Item $run).GetValueNames() -like '*Setup & Check*'))
  check '  leaves no shortcut' (-not (Test-Path $lnk))
  check '  keeps the saved data' (Test-Path "$env:APPDATA\$id")

  New-Item -ItemType Directory $inst | Out-Null; 'x' | Set-Content "$inst\$name.exe"
  check "refuses another program's folder" ((setup $exe) -eq 2 -and @(Get-ChildItem $inst).Count -eq 1)
  Remove-Item $inst -Recurse
} finally {
  if (Test-Path "$inst\uninstall.exe") { [void](uninstall) }
  Remove-Item "$env:APPDATA\$id", "$env:LOCALAPPDATA\$id" -Recurse -Force -EA SilentlyContinue
  if (Test-Path "$inst") { Write-Host "left behind: $inst" }
  Remove-Item $t -Recurse -Force -EA SilentlyContinue
}
if ($script:failed) { "$($script:failed) failed"; exit 1 } else { 'all passed' }

#!/usr/bin/env python3
r"""Windows: `launcher.exe --private-dir`, which guards a portable app's folder.

    python test\portable\win.py [launcher.exe]

No window opens. Run it from a local disk (it uses %TEMP%). Elevated, it also
tries a folder owned by someone else.
"""
import ctypes, os, shutil, subprocess, sys, tempfile
from pathlib import Path

LAUNCHER = Path(sys.argv[1] if len(sys.argv) > 1 else
                Path(__file__).resolve().parents[2] / 'native/launcher-win.exe')
fails = 0
def check(name, ok, detail=''):
    global fails
    fails += not ok
    print('ok  ' if ok else 'FAIL', name, '' if ok else detail)

def guard(p): return subprocess.run([LAUNCHER, '--private-dir', str(p)]).returncode
def ps(cmd):
    # Windows PowerShell started from pwsh 7 inherits its PSModulePath and then
    # can't load Get-Acl's module; let it rebuild its own.
    env = {k: v for k, v in os.environ.items() if k.upper() != 'PSMODULEPATH'}
    return subprocess.run(['powershell', '-NoProfile', '-Command', cmd],
                          capture_output=True, text=True, env=env).stdout.strip()
def rights(p):
    """(inheritance cut off?, {SIDs allowed in})"""
    out = ps(f"$a = Get-Acl -LiteralPath '{p}'; $a.AreAccessRulesProtected; "
             "$a.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier]) | "
             "ForEach-Object { $_.IdentityReference.Value }").split()
    return out[0] == 'True', set(out[1:])

me = ps('[Security.Principal.WindowsIdentity]::GetCurrent().User.Value')
only = {me, 'S-1-5-18', 'S-1-5-32-544'}     # SYSTEM, Administrators
tmp = Path(tempfile.mkdtemp(prefix='tinyjs-private-'))
try:
    d = tmp / 'dätä folder'; (d / 'sub').mkdir(parents=True); (d / 'sub/old.txt').write_text('x')
    subprocess.run(['icacls', d, '/grant', '*S-1-1-0:(OI)(CI)R'], capture_output=True)   # Everyone
    check('set up: Everyone can read', 'S-1-1-0' in rights(d / 'sub/old.txt')[1])
    check('own folder: accepted', guard(d) == 0)
    check('own folder: private', rights(d) == (True, only), rights(d))
    check('files already inside: private', rights(d / 'sub/old.txt')[1] == only, rights(d / 'sub/old.txt'))
    (d / 'new.txt').write_text('x')
    check('new files: private', rights(d / 'new.txt')[1] == only, rights(d / 'new.txt'))
    check('again: accepted, unchanged', guard(d) == 0 and rights(d) == (True, only))
    check('forward slashes', guard(str(d).replace('\\', '/')) == 0)

    j = tmp / 'junction'
    subprocess.run(['cmd', '/c', 'mklink', '/J', str(j), str(d)], capture_output=True)
    check('junction: refused', j.exists() and guard(j) == 3, guard(j))
    check('missing folder: refused', guard(tmp / 'nope') == 2)
    f = tmp / 'file'; f.write_text('x')
    check('a file: refused', guard(f) == 2)

    if ctypes.windll.shell32.IsUserAnAdmin():
        o = tmp / 'other'; o.mkdir()
        subprocess.run(['icacls', o, '/setowner', '*S-1-5-19'], capture_output=True)      # LOCAL SERVICE
        before = rights(o)
        check("another user's folder: refused, untouched", guard(o) == 4 and rights(o) == before, guard(o))
    else:
        print("SKIP another user's folder (needs an elevated prompt)")
    os.rmdir(j)
finally:
    shutil.rmtree(tmp, ignore_errors=True)
print(f'{fails} FAILED' if fails else 'PASS')
sys.exit(bool(fails))

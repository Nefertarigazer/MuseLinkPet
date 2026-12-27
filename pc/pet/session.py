"""Resolve only registered Muse targets. No content or session URL in logs.

Priority: official Windows Muse app -> genuinely installed Chrome Muse PWA ->
a legal Muse HTTPS URL in a configured trusted browser/profile or the default
browser. A launch accepted but not confirmed by a matching window is reported
as Uncertain (pending) so a second window is never opened from one click.
"""
import ctypes as ct
from ctypes import wintypes as wt
import json
import os
from pathlib import Path
import re
import subprocess
import threading
import time
from urllib.parse import urlsplit
import uuid
import webbrowser

HOME = 'https://muse.ai/'
# Chrome web app (PWA) id derived from the muse.ai manifest/start URL.
APP = 'gfbpmoenpijofhfhklehoafnbnjaceph'
SHORT_APP = APP[:5] + APP[-10:]
PFN = 'Facebook.Muse_8xx8rvfyw5nnt'
AUMID = PFN + '!App'
PROFILE = re.compile(r'Default|Profile [1-9][0-9]{0,5}')
BROWSER_NAMES = ('chrome.exe', 'msedge.exe', 'firefox.exe')
INSTALL_DIRS = {
    'chrome.exe': ('Google/Chrome/Application',),
    'msedge.exe': ('Microsoft/Edge/Application',),
    'firefox.exe': ('Mozilla Firefox',),
}
PS = str(Path(os.environ.get('SystemRoot', 'C:/Windows')) /
         'System32/WindowsPowerShell/v1.0/powershell.exe')
SHOW_TIMEOUT = 16.0
POLL = 0.2
SUCCESS_DEBOUNCE = 1.5
UNCERTAIN_COOLDOWN = 25.0

OFFICIAL_PS = r"""
$ErrorActionPreference='Stop'
$p=Get-AppxPackage -Name Facebook.Muse | Where-Object {
  $_.Status -eq 'Ok' -and $_.PackageFamilyName -ceq 'Facebook.Muse_8xx8rvfyw5nnt'
} | Select-Object -First 1
if ($p -and (Get-StartApps | Where-Object { $_.AppID -ceq 'Facebook.Muse_8xx8rvfyw5nnt!App' })) {
  $apps=@(($p | Get-AppxPackageManifest).Package.Applications.Application)
  $app=$apps | Where-Object { $_.Id -ceq 'App' } | Select-Object -First 1
  if ($app -and $app.Executable -and $app.Executable -notmatch '[:/\\]' -and
      $app.Executable -notmatch '\.\.' -and $app.Executable -match '\.exe$') {
    $candidate=Join-Path $p.InstallLocation $app.Executable
    if (Test-Path -LiteralPath $candidate -PathType Leaf) { Write-Output $candidate }
  }
}
"""


class Uncertain(Exception):
    """Launch was accepted (or could not be confirmed) but no matching window yet."""


def _same_path(a, b):
    try:
        return os.path.normcase(os.path.abspath(str(a))) == \
            os.path.normcase(os.path.abspath(str(b)))
    except (OSError, TypeError, ValueError):
        return False


def _browser_candidates(name):
    folder = INSTALL_DIRS.get(name)
    if not folder:
        return []
    out = []
    for key in ('ProgramFiles', 'ProgramFiles(x86)', 'LOCALAPPDATA'):
        base = os.environ.get(key)
        if base:
            out.append(Path(base).joinpath(*folder[0].split('/')) / name)
    return out


def trusted_browser(path):
    """True only for a browser .exe in its standard Windows install folder."""
    try:
        path = Path(path)
        if path.name.lower() not in BROWSER_NAMES or not path.is_file():
            return False
        resolved = path.resolve(strict=True)
    except (OSError, ValueError):
        return False
    for candidate in _browser_candidates(path.name.lower()):
        try:
            if candidate.is_file() and candidate.resolve(strict=True) == resolved:
                return True
        except (OSError, ValueError):
            continue
    return False


def trusted_chrome():
    for candidate in _browser_candidates('chrome.exe'):
        try:
            if candidate.is_file():
                resolved = candidate.resolve(strict=True)
                if trusted_browser(resolved):
                    return resolved
        except (OSError, ValueError):
            continue
    return None


def validate_url(url):
    if not isinstance(url, str) or not url or len(url) > 2048:
        raise ValueError('url')
    if any(ord(c) < 0x20 or ord(c) == 0x7f or c.isspace() or c in '\\<>"' for c in url):
        raise ValueError('url')
    if re.search(r'%(?:0[0-9a-f]|1[0-9a-f]|7f)', url, re.I):
        raise ValueError('url')
    u = urlsplit(url)
    if u.scheme != 'https' or u.username is not None or u.password is not None:
        raise ValueError('url')
    if (u.hostname or '').lower() not in ('muse.ai', 'www.muse.ai'):
        raise ValueError('url')
    try:
        port = u.port
    except ValueError:
        raise ValueError('url')
    if port not in (None, 443):
        raise ValueError('url')
    if u.netloc.lower() not in ('muse.ai', 'www.muse.ai', 'muse.ai:443', 'www.muse.ai:443'):
        raise ValueError('url')
    return url


def validate(config, data=None, check_profile=True):
    if not isinstance(config, dict):
        raise ValueError('config')
    raw_url = config.get('session_url')
    raw_profile = config.get('session_profile')
    raw_browser = config.get('session_browser')
    if any(v is not None and not isinstance(v, str)
           for v in (raw_url, raw_profile, raw_browser)):
        raise ValueError('config')
    url = raw_url or HOME
    profile = raw_profile or ''
    browser = raw_browser or ''
    if profile and not PROFILE.fullmatch(profile):
        raise ValueError('profile')
    if browser:
        path = Path(browser)
        if not path.is_absolute() or path.name.lower() not in BROWSER_NAMES:
            raise ValueError('browser')
        if not trusted_browser(path):
            raise ValueError('browser')
        if check_profile and profile and path.name.lower() in ('chrome.exe', 'msedge.exe'):
            if path.name.lower() == 'chrome.exe':
                root = Path(data) if data is not None else \
                    Path(os.environ.get('LOCALAPPDATA', '')) / 'Google/Chrome/User Data'
            else:
                root = Path(os.environ.get('LOCALAPPDATA', '')) / 'Microsoft/Edge/User Data'
            if not profile_known(root, profile):
                raise ValueError('profile')
    validate_url(url)
    return url, profile, browser


def profile_known(data, profile):
    if not PROFILE.fullmatch(profile or ''):
        return False
    try:
        data = Path(data)
        if not (data / profile).is_dir():
            return False
        cache = json.loads((data / 'Local State').read_text(encoding='utf-8'))
        profiles = cache['profile']['info_cache']
        return profile in profiles and (data / profile / 'Preferences').is_file()
    except (OSError, ValueError, KeyError, TypeError):
        return False


def _under(root, path):
    try:
        root = root.resolve(strict=True)
        target = path.resolve(strict=True)
        return target == root or root in target.parents
    except (OSError, ValueError):
        return False


def resources_valid(data, profile):
    """Chrome's own installed-web-app resources for the exact Muse app id."""
    try:
        data = Path(data)
        if not PROFILE.fullmatch(profile or '') or not profile_known(data, profile):
            return False
        base = data / profile / 'Web Applications'
        crx = base / ('_crx_' + APP)
        resources = base / 'Manifest Resources' / APP
        if not (_under(data, crx) and _under(data, resources)):
            return False
        if not (crx.is_dir() and resources.is_dir()):
            return False
        ico = [p for p in crx.iterdir()
               if p.is_file() and p.suffix.lower() == '.ico' and p.stat().st_size > 0]
        icons = resources / 'Icons'
        png = [p for p in icons.iterdir()
               if p.is_file() and p.suffix.lower() == '.png' and p.stat().st_size > 0] \
            if icons.is_dir() else []
        return bool(ico) and bool(png)
    except (OSError, ValueError):
        return False


def parse_uninstall(command, data):
    """Parse a Chrome web-app UninstallString; return (profile, chrome path)."""
    if not isinstance(command, str):
        return None
    m = re.fullmatch(r'\s*"([^"]+)"(?:\s+(.*?))?\s*', command)
    if not m:
        return None
    exe = Path(m.group(1))
    if exe.name.lower() != 'chrome.exe':
        return None
    args = m.group(2) or ''
    tokens = {}
    pos = 0
    for match in re.finditer(
            r'--(user-data-dir|profile-directory|uninstall-app-id)='
            r'(?:"([^"]*)"|(\S+))', args):
        if args[pos:match.start()].strip():
            return None
        key = match.group(1)
        if key in tokens:
            return None
        tokens[key] = match.group(2) if match.group(2) is not None else match.group(3)
        pos = match.end()
    if args[pos:].strip():
        return None
    if set(tokens) not in ({'profile-directory', 'uninstall-app-id'},
                           {'profile-directory', 'uninstall-app-id', 'user-data-dir'}):
        return None
    if tokens['uninstall-app-id'].lower() != APP:
        return None
    profile = tokens['profile-directory']
    if not PROFILE.fullmatch(profile):
        return None
    if 'user-data-dir' in tokens:
        if not _same_path(Path(tokens['user-data-dir']), data):
            return None
    else:
        standard = Path(os.environ.get('LOCALAPPDATA', '')) / 'Google/Chrome/User Data'
        if not _same_path(standard, data):
            return None
    return profile, exe


def display_icon_path(value):
    if not isinstance(value, str) or not value.strip():
        return None
    value = value.strip()
    if value.startswith('"'):
        end = value.find('"', 1)
        return Path(value[1:end]) if end > 1 else None
    value = re.sub(r',\s*-?\d+\s*$', '', value).strip()
    return Path(value) if value else None


def uninstall_entries():
    """(UninstallString, DisplayIcon) pairs from the current user's Uninstall key."""
    out = []
    try:
        import winreg
        root = winreg.OpenKey(winreg.HKEY_CURRENT_USER,
                              r'Software\Microsoft\Windows\CurrentVersion\Uninstall')
    except (ImportError, OSError):
        return out
    with root:
        for i in range(winreg.QueryInfoKey(root)[0]):
            try:
                with winreg.OpenKey(root, winreg.EnumKey(root, i)) as key:
                    command = winreg.QueryValueEx(key, 'UninstallString')[0]
                    icon = winreg.QueryValueEx(key, 'DisplayIcon')[0]
                out.append((command, icon))
            except (OSError, ValueError, TypeError):
                continue
    return out


def installed(preferred='', data=None):
    """Installed Chrome Muse PWAs as sorted (profile, chrome.exe) pairs.

    Discovery uses two genuine Chrome artifacts for the exact Muse app id:
    HKCU Uninstall registration (when present) and Chrome's profile web-app
    resources. Both require a trusted Chrome executable, a known profile with
    Local State/Preferences, and validated icon/manifest resources; residue or
    missing files are rejected.
    """
    if not data:
        data = Path(os.environ.get('LOCALAPPDATA', '')) / 'Google/Chrome/User Data'
    data = Path(data)
    chrome = trusted_chrome()
    if not chrome:
        return []
    try:
        cache = json.loads((data / 'Local State').read_text(encoding='utf-8'))
        profiles = set(cache['profile']['info_cache'])
    except (OSError, ValueError, KeyError, TypeError):
        return []
    matches = set()
    # 1. Registry Uninstall entries written by Chrome for installed web apps.
    for command, raw_icon in uninstall_entries():
        parsed = parse_uninstall(command, data)
        if not parsed:
            continue
        profile, browser = parsed
        icon = display_icon_path(raw_icon)
        if (profile not in profiles or not trusted_browser(browser)
                or browser.name.lower() != 'chrome.exe'
                or not resources_valid(data, profile) or icon is None):
            continue
        expected = data / profile / 'Web Applications' / ('_crx_' + APP)
        if icon.is_file() and _same_path(icon.parent, expected) and _under(data, icon):
            matches.add((profile, chrome))
    # 2. Chrome profile web-app resources (also covers installs whose
    #    Uninstall entry is missing or was removed, e.g. custom user-data-dir).
    for profile in profiles:
        if resources_valid(data, profile):
            matches.add((profile, chrome))
    return sorted(matches, key=lambda pair: (
        pair[0] != preferred, pair[0] != 'Default', pair[0], str(pair[1])))


def powershell(script, timeout=8):
    return subprocess.run(
        [PS, '-NoProfile', '-NonInteractive', '-Command',
         '[Console]::OutputEncoding=[Text.Encoding]::UTF8;' + script],
        capture_output=True, encoding='utf-8-sig', errors='replace', timeout=timeout,
        creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0), check=True).stdout.strip()


def official():
    """Path of the current user's registered official Windows Muse executable."""
    try:
        out = powershell(OFFICIAL_PS)
    except (OSError, subprocess.SubprocessError) as exc:
        raise Uncertain('official probe failed') from exc
    if not out or '\n' in out or '\r' in out:
        return None
    path = Path(out)
    try:
        return path if path.is_file() and path.suffix.lower() == '.exe' else None
    except OSError:
        return None


def method(ptr, index, *types):
    table = ct.cast(ptr, ct.POINTER(ct.POINTER(ct.c_void_p))).contents
    return ct.WINFUNCTYPE(ct.c_long, ct.c_void_p, *types)(table[index])


def window_id(hwnd):
    # IPropertyStore on the top-level window, PKEY_AppUserModel_ID.
    ptr = ct.c_void_p()
    iid = uuid.UUID('886d8eeb-8cf2-4446-8d02-cdba1dbdcf99').bytes_le
    key = uuid.UUID('9f4c2855-9f79-4b39-a8d0-e1d42de1d5f3').bytes_le + (5).to_bytes(4, 'little')
    value = (ct.c_uint64 * 3)()
    if ct.windll.shell32.SHGetPropertyStoreForWindow(wt.HWND(hwnd), iid, ct.byref(ptr)):
        return ''
    try:
        if not method(ptr, 5, ct.c_void_p, ct.c_void_p)(ptr, key, value) and value[0] == 31:
            return ct.wstring_at(value[1])
        return ''
    finally:
        ct.windll.ole32.PropVariantClear(value)
        method(ptr, 2)(ptr)


def windows(exe):
    """Visible titled top-level windows owned by exe: (hwnd, pid, AUMID)."""
    user, kernel = ct.windll.user32, ct.windll.kernel32
    kernel.OpenProcess.restype = wt.HANDLE
    kernel.OpenProcess.argtypes = (wt.DWORD, wt.BOOL, wt.DWORD)
    kernel.CloseHandle.argtypes = (wt.HANDLE,)
    kernel.CloseHandle.restype = wt.BOOL
    kernel.QueryFullProcessImageNameW.argtypes = (wt.HANDLE, wt.DWORD, wt.LPWSTR,
                                                  ct.POINTER(wt.DWORD))
    target = os.path.normcase(os.path.normpath(str(exe)))
    result = []
    init = ct.windll.ole32.CoInitialize(None)

    @ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def visit(handle, _):
        if not user.IsWindowVisible(handle) or not user.GetWindowTextLengthW(handle):
            return True
        pid = wt.DWORD()
        user.GetWindowThreadProcessId(handle, ct.byref(pid))
        process = wt.HANDLE(kernel.OpenProcess(0x1000, False, pid))
        if process:
            try:
                size = wt.DWORD(1024)
                buf = ct.create_unicode_buffer(size.value)
                if (kernel.QueryFullProcessImageNameW(process, 0, buf, ct.byref(size)) and
                        os.path.normcase(os.path.normpath(buf.value)) == target):
                    result.append((handle, pid.value, window_id(handle)))
            finally:
                kernel.CloseHandle(process)
        return True

    try:
        user.EnumWindows(visit, 0)
    finally:
        if init >= 0:
            ct.windll.ole32.CoUninitialize()
    return result


def activate():
    ptr = ct.c_void_p()
    cls = uuid.UUID('45ba127d-10a8-46ea-8ab7-56ea9078943c').bytes_le
    iid = uuid.UUID('2e941141-7f97-4756-ba1d-9decde894a3d').bytes_le
    if ct.windll.ole32.CoCreateInstance(cls, None, 4, iid, ct.byref(ptr)):
        raise OSError('activation manager')
    try:
        pid = wt.DWORD()
        if method(ptr, 3, wt.LPCWSTR, wt.LPCWSTR, wt.DWORD, ct.c_void_p)(
                ptr, AUMID, None, 0, ct.byref(pid)):
            raise OSError('activate failed')
    finally:
        method(ptr, 2)(ptr)


def launch(argv, popen=subprocess.Popen):
    return popen(list(map(str, argv)), cwd=str(Path(argv[0]).parent),
                 creationflags=getattr(subprocess, 'DETACHED_PROCESS', 0) |
                 getattr(subprocess, 'CREATE_NEW_PROCESS_GROUP', 0))


def foreground(hwnd):
    """Restore (if minimized) and bring an existing window to the foreground."""
    user = ct.windll.user32
    user.GetForegroundWindow.restype = wt.HWND
    user.SetForegroundWindow.argtypes = (wt.HWND,)
    user.BringWindowToTop.argtypes = (wt.HWND,)
    user.ShowWindow.argtypes = (wt.HWND, ct.c_int)
    user.IsIconic.argtypes = (wt.HWND,)
    if user.IsIconic(hwnd):
        user.ShowWindow(hwnd, 9)
    if user.GetForegroundWindow() != hwnd:
        previous = user.GetForegroundWindow()
        prev_thread = user.GetWindowThreadProcessId(previous, None) if previous else 0
        this_thread = ct.windll.kernel32.GetCurrentThreadId()
        attached = False
        if prev_thread and prev_thread != this_thread:
            attached = bool(user.AttachThreadInput(this_thread, prev_thread, True))
        try:
            user.BringWindowToTop(hwnd)
            user.SetForegroundWindow(hwnd)
        finally:
            if attached:
                user.AttachThreadInput(this_thread, prev_thread, False)
    return user.GetForegroundWindow() == hwnd


def show(exe, accept, start, timeout=None, poll=None):
    user = ct.windll.user32
    started = False
    process = None
    until = time.monotonic() + (SHOW_TIMEOUT if timeout is None else timeout)
    step = POLL if poll is None else poll
    while True:
        for hwnd, pid, app in windows(exe):
            if accept(app):
                was_foreground = foreground(hwnd)
                if user.IsIconic(hwnd):
                    time.sleep(.05)
                    if user.IsIconic(hwnd):
                        raise Uncertain('still minimized')
                return dict(pid=pid, hwnd=hwnd, app=app, launched=started,
                            foreground=was_foreground)
        if not started:
            process = start()
            started = True
        elif process and process.poll() not in (None, 0):
            raise OSError('launch exited')
        if time.monotonic() >= until:
            raise Uncertain('no matching window')
        time.sleep(step)


def chrome_app_match(app, profile, data):
    """Chrome shortens long web-app ids in the window AUMID."""
    if not isinstance(app, str) or not app:
        return False
    data_base = Path(data).name.replace(' ', '')
    prof = profile.replace(' ', '')
    got = app.casefold()
    for appid in (SHORT_APP, APP):
        for middle in ('%s.%s' % (data_base, prof), prof):
            if got == ('Chrome._crx_%s.%s' % (appid, middle)).casefold():
                return True
    return False


class Session:
    def __init__(self, data=None, opener=webbrowser.open, popen=subprocess.Popen,
                 clock=time.monotonic):
        if data:
            self.data = Path(data)
        else:
            self.data = Path(os.environ.get('LOCALAPPDATA', '')) / 'Google/Chrome/User Data'
        self.opener = opener
        self.popen = popen
        self.clock = clock
        self._lock = threading.Lock()
        self._until = 0.0
        self._last = None
        self._last_key = None

    def validate(self, config):
        return validate(config, self.data)

    def desktop(self):
        path = official()
        if path:
            return show(path, lambda app: app in ('', AUMID), activate)
        return None

    def chrome(self, profile):
        for name, exe in installed(profile, self.data):
            exe = Path(exe)
            if exe.name.lower() != 'chrome.exe' or not trusted_browser(exe):
                continue

            def match(app, name=name):
                return chrome_app_match(app, name, self.data)

            try:
                return show(exe, match, lambda exe=exe, name=name: launch(
                    [exe, '--user-data-dir=' + str(self.data),
                     '--profile-directory=' + name, '--app-id=' + APP], self.popen))
            except OSError:
                continue
        return None

    def web(self, url, profile, browser):
        if browser:
            path = Path(browser)
            if not trusted_browser(path):
                raise ValueError('browser')
            args = [str(path)]
            if path.name.lower() == 'chrome.exe':
                args.append('--user-data-dir=' + str(self.data))
                if profile:
                    args.append('--profile-directory=' + profile)
            elif profile:
                args.append('--profile-directory=' + profile)
            try:
                process = launch(args + [url], self.popen)
            except OSError:
                raise
            time.sleep(.4)
            if process and process.poll() not in (None, 0):
                raise OSError('browser exited')
            return self.verify_web(path.name.lower()[:-4])
        try:
            opened = self.opener(url)
        except OSError:
            opened = False
        if not opened:
            raise OSError('default browser')
        return self.verify_web()

    def verify_web(self, name=None):
        # Never return the address bar value to the caller. Browser UI only.
        names = ['chrome', 'msedge', 'firefox'] if name not in ('chrome', 'msedge', 'firefox') \
            else [name]
        quoted = ','.join("'" + n + "'" for n in names)
        try:
            result = powershell(r"""
            Add-Type -AssemblyName UIAutomationClient,UIAutomationTypes
            $e=[Windows.Automation.AutomationElement]
            $cond=New-Object Windows.Automation.PropertyCondition($e::ControlTypeProperty,[Windows.Automation.ControlType]::Edit)
            for($i=0;$i -lt 30;$i++){
              foreach($p in Get-Process -Name """ + quoted + r""" -ErrorAction SilentlyContinue){
                if(!$p.MainWindowHandle){continue}
                try{$w=$e::FromHandle($p.MainWindowHandle)}catch{continue}
                foreach($v in $w.FindAll('Descendants',$cond)){
                  if($v.Current.AccessKey -ne 'Ctrl+L' -and $v.Current.AcceleratorKey -ne 'Ctrl+L' -and
                      $v.Current.AutomationId -notin 'addressEditBox','urlbar-input','omnibox') {continue}
                  try{$s=$v.GetCurrentPattern([Windows.Automation.ValuePattern]::Pattern).Current.Value}catch{continue}
                  if($s -match '^(https://)?(www\.)?muse\.ai([/?#]|$)'){Write-Output "$($p.Id) $($p.MainWindowHandle)";exit}
                }
              }
              Start-Sleep -Milliseconds 400
            }""", timeout=20)
        except (OSError, subprocess.SubprocessError) as exc:
            raise Uncertain('web verification failed') from exc
        if not result:
            raise Uncertain('no muse.ai browser window')
        try:
            pid, hwnd = result.split()
            return dict(pid=int(pid), hwnd=int(hwnd))
        except ValueError as exc:
            raise Uncertain('web verification result') from exc

    def resolve(self, config):
        url, profile, browser = self.validate(config)
        for tier, action in [('official', self.desktop),
                             ('chrome', lambda: self.chrome(profile)),
                             ('web', lambda: self.web(url, profile, browser))]:
            try:
                result = action()
            except (OSError, subprocess.SubprocessError):
                continue
            if result:
                return dict(tier=tier, **result)
        raise OSError('no Muse target')

    def open(self, config):
        # Invalid configuration is reported before any debounce or launch.
        url, profile, browser = self.validate(config)
        key = (url, profile, browser)
        if not self._lock.acquire(False):
            raise Uncertain('another open is in progress')
        try:
            if self.clock() < self._until:
                if self._last is not None and self._last_key == key:
                    return dict(self._last)
                raise Uncertain('recent launch is still unconfirmed')
            try:
                result = self.resolve(config)
            except Uncertain:
                self._until = self.clock() + UNCERTAIN_COOLDOWN
                self._last = None
                self._last_key = None
                raise
            self._until = self.clock() + SUCCESS_DEBOUNCE
            self._last = dict(result)
            self._last_key = key
            return result
        finally:
            self._lock.release()

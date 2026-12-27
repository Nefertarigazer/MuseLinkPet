import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'pc'))
from pet import session
from pet.session import (APP, AUMID, SHORT_APP, Session, Uncertain, chrome_app_match,
                         display_icon_path, parse_uninstall, profile_known, resources_valid)


class FakeClock:
    def __init__(self, value=100.0):
        self.value = value

    def __call__(self):
        return self.value


class FakeProcess:
    def __init__(self, code=None):
        self.code = code

    def poll(self):
        return self.code


class Env:
    """Isolated standard-install Chrome path + Chrome user data root."""

    def __init__(self, base):
        self.base = Path(base)
        self.program = self.base / 'ProgramFiles'
        self.local = self.base / 'LocalAppData'
        self.chrome = self.program / 'Google/Chrome/Application/chrome.exe'
        self.chrome.parent.mkdir(parents=True)
        self.chrome.write_bytes(b'')
        self.data = self.local / 'Google/Chrome/User Data'
        self.env = {'SystemRoot': os.environ.get('SystemRoot', 'C:/Windows'),
                    'ProgramFiles': str(self.program),
                    'LOCALAPPDATA': str(self.local)}

    def patch(self):
        return mock.patch.dict(os.environ, self.env, clear=True)


def make_profile(env, profile='Default', *, app=APP, preferences=True, crx=True,
                 resources=True, ico=True, png=True):
    data = env.data
    if not (data / profile).is_dir():
        (data / profile).mkdir(parents=True)
    if preferences:
        (data / profile / 'Preferences').write_text('{}', encoding='utf-8')
    base = data / profile / 'Web Applications'
    if crx:
        crx_dir = base / ('_crx_' + app)
        crx_dir.mkdir(parents=True, exist_ok=True)
        if ico:
            (crx_dir / 'Muse.ico').write_bytes(b'icon')
    if resources:
        icons = base / 'Manifest Resources' / app / 'Icons'
        icons.mkdir(parents=True, exist_ok=True)
        if png:
            (icons / '64.png').write_bytes(b'png')
    return data / profile / 'Web Applications'


def write_local_state(env, profiles):
    data = env.data
    data.mkdir(parents=True, exist_ok=True)
    info = {p: {'name': p} for p in profiles}
    (data / 'Local State').write_text(json.dumps({'profile': {'info_cache': info}}),
                                      encoding='utf-8')


class ValidationTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.env = Env(self.temp.name)
        self.patcher = self.env.patch()
        self.patcher.start()
        self.addCleanup(self.patcher.stop)

    def test_defaults_and_legal_muse_urls(self):
        self.assertEqual(session.validate({}, self.env.data),
                         ('https://muse.ai/', '', ''))
        for url in ('https://muse.ai/', 'https://www.muse.ai/chat?x=1',
                    'https://muse.ai:443/room#top'):
            with self.subTest(url=url):
                self.assertEqual(session.validate({'session_url': url}, self.env.data)[0], url)

    def test_rejects_illegal_urls_profiles_and_browsers(self):
        with self.assertRaises(ValueError):
            session.validate('not a dict', self.env.data)
        for url in ('file:///secret', 'http://muse.ai/', 'https://example.test/chat',
                    'https://muse.ai.evil.com/', 'https://user' + '@' + 'muse.ai/',
                    'https://muse.ai:8443/', 'https://muse.ai/a\nb',
                    'https://muse.ai/%0d%0a', 'https://muse.ai/"x"',
                    'https://muse.ai/\\evil'):
            with self.subTest(url=url):
                with self.assertRaises(ValueError):
                    session.validate({'session_url': url}, self.env.data)
        for bad in (dict(session_url=123), dict(session_profile=17), dict(session_browser=[])):
            with self.assertRaises(ValueError):
                session.validate(bad, self.env.data)
        for profile in ('..\\x', 'Profile 0', 'Profile 01', 'Default ', 'Guest'):
            with self.subTest(profile=profile):
                with self.assertRaises(ValueError):
                    session.validate({'session_profile': profile}, self.env.data)
        for browser in ('chrome.exe', './chrome.exe',
                        str(self.env.chrome.with_name('evil.exe')),
                        str(Path(self.temp.name) / 'chrome.exe')):
            with self.subTest(browser=browser):
                with self.assertRaises(ValueError):
                    session.validate({'session_browser': browser}, self.env.data)
        self.assertEqual(session.validate({'session_browser': str(self.env.chrome)},
                                          self.env.data)[2], str(self.env.chrome))

    def test_configured_chrome_profile_must_exist(self):
        config = dict(session_browser=str(self.env.chrome), session_profile='Profile 4')
        with self.assertRaises(ValueError):
            session.validate(config, self.env.data)
        write_local_state(self.env, ['Profile 4'])
        with self.assertRaises(ValueError):      # profile dir/preferences still missing
            session.validate(config, self.env.data)
        make_profile(self.env, 'Profile 4')
        self.assertEqual(session.validate(config, self.env.data)[1], 'Profile 4')

    def test_trusted_browser_only_standard_install_paths(self):
        self.assertTrue(session.trusted_browser(self.env.chrome))
        self.assertEqual(session.trusted_chrome(), self.env.chrome.resolve())
        self.assertFalse(session.trusted_browser(self.env.chrome.with_name('msedge.exe')))


class OfficialTests(unittest.TestCase):
    def test_official_validates_probe_output_and_probe_failure_is_pending(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        exe = Path(temp.name) / 'Muse.Root.exe'
        exe.write_bytes(b'')
        with mock.patch.object(session, 'powershell', return_value=str(exe)):
            self.assertEqual(session.official(), exe)
        for out in ('', 'two\nlines', str(exe.with_suffix('.txt')), str(exe) + ' '):
            with self.subTest(out=out):
                with mock.patch.object(session, 'powershell', return_value=out):
                    self.assertIsNone(session.official())
        with mock.patch.object(session, 'powershell',
                               side_effect=subprocess.CalledProcessError(1, 'ps')):
            with self.assertRaises(Uncertain):
                session.official()
        with mock.patch.object(session, 'powershell',
                               side_effect=subprocess.TimeoutExpired('ps', 8)):
            with self.assertRaises(Uncertain):
                session.official()


class DiscoveryTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.env = Env(self.temp.name)
        self.patcher = self.env.patch()
        self.patcher.start()
        self.addCleanup(self.patcher.stop)
        self.entries = mock.patch.object(session, 'uninstall_entries', return_value=[])
        self.entries.start()
        self.addCleanup(self.entries.stop)

    def test_chrome_app_aumid_matching(self):
        data = Path(r'D:\x\testchrome')
        self.assertTrue(chrome_app_match('Chrome._crx_gfbpmfnbnjaceph.testchrome.Default',
                                         'Default', data))
        self.assertTrue(chrome_app_match('Chrome._crx_%s.UserData.Profile4' % SHORT_APP,
                                         'Profile 4', Path('C:/Data/Chrome/User Data')))
        self.assertTrue(chrome_app_match('Chrome._crx_%s.Default' % APP, 'Default', data))
        for app in ('Chrome.UserData.Profile2', 'Chrome.testchrome.Default',
                    'Chrome._crx_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.testchrome.Default',
                    'Chrome._crx_%s.other.Default' % SHORT_APP,
                    'Chrome._crx_%s.testchrome.Profile 4' % SHORT_APP, ''):
            with self.subTest(app=app):
                self.assertFalse(chrome_app_match(app, 'Default', data))

    def test_parse_uninstall_accepts_only_exact_chrome_muse_forms(self):
        exe = str(self.env.chrome)
        default_data = self.env.data
        self.assertEqual(parse_uninstall(
            '"%s" --profile-directory=Default --uninstall-app-id=%s' % (exe, APP),
            default_data), ('Default', Path(exe)))
        custom = Path(self.temp.name) / 'custom'
        self.assertEqual(parse_uninstall(
            '"%s" --user-data-dir="%s" --profile-directory="Profile 4" --uninstall-app-id=%s'
            % (exe, custom, APP), custom), ('Profile 4', Path(exe)))
        self.assertEqual(parse_uninstall(
            '"%s" --uninstall-app-id=%s --profile-directory=Default' % (exe, APP),
            default_data), ('Default', Path(exe)))
        bad = [
            '"%s" --user-data-dir="%s" --profile-directory=Default --uninstall-app-id=%s' % (exe, custom, 'a' * 32),
            '"%s" --profile-directory=Default --uninstall-app-id=%s --extra' % (exe, APP),
            '"%s" --profile-directory=Default --uninstall-app-id=%s' % (str(self.env.chrome.with_name('msedge.exe')), APP),
            '"%s" --profile-directory=..\\x --uninstall-app-id=%s' % (exe, APP),
            '%s --profile-directory=Default --uninstall-app-id=%s' % (exe, APP),
            '"%s" --profile-directory=Default --profile-directory=Profile 1 --uninstall-app-id=%s' % (exe, APP),
            None, '', 123,
        ]
        for command in bad:
            with self.subTest(command=command):
                self.assertIsNone(parse_uninstall(command, default_data))
        custom_bad = custom.with_name('another')
        self.assertIsNone(parse_uninstall(
            '"%s" --user-data-dir="%s" --profile-directory=Default --uninstall-app-id=%s'
            % (exe, custom, APP), custom_bad))

    def test_display_icon_formats(self):
        self.assertEqual(display_icon_path(r'C:\a\b.ico'), Path(r'C:\a\b.ico'))
        self.assertEqual(display_icon_path(r'C:\a\b.ico,0'), Path(r'C:\a\b.ico'))
        self.assertEqual(display_icon_path(r'"C:\a\b.ico",3'), Path(r'C:\a\b.ico'))
        self.assertIsNone(display_icon_path(''))
        self.assertIsNone(display_icon_path(None))

    def test_installed_discovers_profile_resources_and_orders_candidates(self):
        write_local_state(self.env, ['Default', 'Profile 4', 'Profile 2'])
        for profile in ('Default', 'Profile 4', 'Profile 2'):
            make_profile(self.env, profile)
        found = session.installed('Profile 4', self.env.data)
        self.assertEqual([p for p, _ in found], ['Profile 4', 'Default', 'Profile 2'])
        self.assertTrue(all(b == self.env.chrome.resolve() for _, b in found))
        # Configured unknown profile falls back to deterministic Default-first order.
        self.assertEqual([p for p, _ in session.installed('Profile 9', self.env.data)],
                         ['Default', 'Profile 2', 'Profile 4'])
        # Registry entry is validated and deduplicated against profile discovery.
        icon = self.env.data / 'Default/Web Applications' / ('_crx_' + APP) / 'Muse.ico'
        command = '"%s" --profile-directory=Default --uninstall-app-id=%s' % (self.env.chrome, APP)
        with mock.patch.object(session, 'uninstall_entries', return_value=[(command, str(icon))]):
            self.assertEqual(session.installed('Default', self.env.data),
                             session.installed('Default', self.env.data))

    def test_residue_and_missing_resources_are_rejected(self):
        write_local_state(self.env, ['Default'])
        make_profile(self.env, 'Default')
        self.assertTrue(resources_valid(self.env.data, 'Default'))
        # Profile not listed in Local State.
        self.assertFalse(resources_valid(self.env.data, 'Profile 4'))
        with mock.patch.object(session, 'uninstall_entries', return_value=[]):
            # Broken icon / manifest resources / preferences variants.
            for kwargs in (dict(ico=False), dict(png=False), dict(crx=False),
                           dict(resources=False), dict(preferences=False)):
                with self.subTest(kwargs=kwargs):
                    temp = tempfile.TemporaryDirectory()
                    self.addCleanup(temp.cleanup)
                    env = Env(temp.name)
                    with env.patch():
                        write_local_state(env, ['Default'])
                        make_profile(env, 'Default', **kwargs)
                        self.assertEqual(session.installed('Default', env.data), [])
                        self.assertFalse(resources_valid(env.data, 'Default'))
            # Stale registry entry with missing/stale resources and wrong profile.
            command = '"%s" --profile-directory=Default --uninstall-app-id=%s' % (self.env.chrome, APP)
            stale = str(self.env.data / 'Default/Web Applications' / ('_crx_' + APP) / 'missing.ico')
            with mock.patch.object(session, 'uninstall_entries',
                                   return_value=[(command, stale)]):
                self.assertEqual([p for p, _ in session.installed('', self.env.data)], ['Default'])
            # No trusted Chrome executable -> nothing discovered even with resources.
            with mock.patch.object(session, 'trusted_chrome', return_value=None):
                self.assertEqual(session.installed('Default', self.env.data), [])
            # Missing Local State -> no profile validation possible.
            (self.env.data / 'Local State').unlink()
            self.assertEqual(session.installed('Default', self.env.data), [])
            self.assertFalse(profile_known(self.env.data, 'Default'))


class ResolveTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.env = Env(self.temp.name)
        self.patcher = self.env.patch()
        self.patcher.start()
        self.addCleanup(self.patcher.stop)
        write_local_state(self.env, ['Default'])
        make_profile(self.env, 'Default')
        self.session = Session(data=self.env.data, opener=mock.Mock(return_value=True),
                               popen=mock.Mock(), clock=FakeClock())
        self.entries = mock.patch.object(session, 'uninstall_entries', return_value=[])
        self.entries.start()
        self.addCleanup(self.entries.stop)

    def test_priority_official_then_chrome_then_web(self):
        calls = []
        with mock.patch.object(session, 'official', return_value=Path(r'C:\WIN\Muse.Root.exe')), \
             mock.patch.object(session, 'show', side_effect=lambda *a: (calls.append('official'), dict(pid=1, hwnd=2, app='', launched=False, foreground=True))[1]):
            result = self.session.resolve({})
            self.assertEqual(result['tier'], 'official')
            self.assertEqual(calls, ['official'])
        self.assertFalse(self.session.opener.called)

        def show(exe, accept, start):
            if 'chrome.exe' in str(exe).lower():
                calls.append('chrome')
                return dict(pid=3, hwnd=4, app='Chrome._crx_%s.testchrome.Default' % SHORT_APP,
                            launched=True, foreground=True)
            return None

        calls.clear()
        with mock.patch.object(session, 'official', return_value=None), \
             mock.patch.object(session, 'trusted_browser', return_value=True), \
             mock.patch.object(session, 'show', side_effect=show):
            result = self.session.resolve({})
            self.assertEqual(result['tier'], 'chrome')
            self.assertEqual(calls, ['chrome'])
        # PWA launch truly failing (OSError) falls through to the web tier.
        calls.clear()
        with mock.patch.object(session, 'official', return_value=None), \
             mock.patch.object(session, 'trusted_browser', return_value=True), \
             mock.patch.object(session, 'show', side_effect=OSError), \
             mock.patch.object(session, 'launch', return_value=FakeProcess()), \
             mock.patch.object(session, 'time') as fake_time, \
             mock.patch.object(Session, 'verify_web', return_value=dict(pid=5, hwnd=6)):
            fake_time.sleep.return_value = None
            result = self.session.resolve(dict(session_browser=str(self.env.chrome)))
            self.assertEqual(result, dict(tier='web', pid=5, hwnd=6))
            self.session.opener.assert_not_called()

    def test_official_uncertain_does_not_open_chrome_or_web(self):
        with mock.patch.object(session, 'official', return_value=Path(r'C:\WIN\Muse.Root.exe')), \
             mock.patch.object(session, 'show', side_effect=Uncertain), \
             mock.patch.object(session, 'installed') as installed, \
             mock.patch.object(Session, 'verify_web') as verify:
            with self.assertRaises(Uncertain):
                self.session.resolve({})
            installed.assert_not_called()
            verify.assert_not_called()
        self.session.opener.assert_not_called()

    def test_web_configured_browser_profile_and_default_browser(self):
        with mock.patch.object(session, 'official', return_value=None), \
             mock.patch.object(session, 'installed', return_value=[]), \
             mock.patch.object(session, 'launch', return_value=FakeProcess()) as launch, \
             mock.patch.object(Session, 'verify_web', return_value=dict(pid=7, hwnd=8)) as verify, \
             mock.patch.object(session.time, 'sleep'):
            config = dict(session_url='https://muse.ai/chat', session_browser=str(self.env.chrome),
                          session_profile='Default')
            result = self.session.resolve(config)
            self.assertEqual(result, dict(tier='web', pid=7, hwnd=8))
            argv = launch.call_args.args[0]
            self.assertEqual(argv[0], str(self.env.chrome))
            self.assertIn('--user-data-dir=' + str(self.env.data), argv)
            self.assertIn('--profile-directory=Default', argv)
            self.assertEqual(argv[-1], 'https://muse.ai/chat')
            verify.assert_called_with('chrome')
            self.session.opener.assert_not_called()
        # No configured browser -> system default browser gets the URL.
        with mock.patch.object(session, 'official', return_value=None), \
             mock.patch.object(session, 'installed', return_value=[]), \
             mock.patch.object(Session, 'verify_web', return_value=dict(pid=9, hwnd=10)) as verify:
            self.session.opener.reset_mock()
            result = self.session.resolve(dict(session_url='https://www.muse.ai/x'))
            self.assertEqual(result, dict(tier='web', pid=9, hwnd=10))
            self.session.opener.assert_called_once_with('https://www.muse.ai/x')
            verify.assert_called_with()
        # Configured browser process exits with error -> open failure, no default fallback.
        with mock.patch.object(session, 'official', return_value=None), \
             mock.patch.object(session, 'installed', return_value=[]), \
             mock.patch.object(session, 'launch', return_value=FakeProcess(3)), \
             mock.patch.object(session.time, 'sleep'):
            self.session.opener.reset_mock()
            with self.assertRaises(OSError):
                self.session.resolve(dict(session_browser=str(self.env.chrome)))
            self.session.opener.assert_not_called()
        # Default browser reports failure -> open failure.
        self.session.opener.return_value = False
        with mock.patch.object(session, 'official', return_value=None), \
             mock.patch.object(session, 'installed', return_value=[]):
            with self.assertRaises(OSError):
                self.session.resolve({})

    def test_web_unconfirmed_does_not_fall_back_or_open_second_window(self):
        with mock.patch.object(session, 'official', return_value=None), \
             mock.patch.object(session, 'installed', return_value=[]), \
             mock.patch.object(session, 'launch', return_value=FakeProcess()) as launch, \
             mock.patch.object(Session, 'verify_web', side_effect=Uncertain), \
             mock.patch.object(session.time, 'sleep'):
            with self.assertRaises(Uncertain):
                self.session.resolve(dict(session_browser=str(self.env.chrome)))
            launch.assert_called_once()
            self.session.opener.assert_not_called()

    def test_show_waits_for_window_and_is_pending_on_timeout_or_failed_start(self):
        start = mock.Mock(return_value=FakeProcess())
        with mock.patch.object(session, 'windows', return_value=[]), \
             mock.patch.object(session, 'SHOW_TIMEOUT', .05), \
             mock.patch.object(session, 'POLL', .01):
            with self.assertRaises(Uncertain):
                session.show(Path(r'C:\a\Muse.Root.exe'), lambda app: True, start)
            start.assert_called_once()
        with mock.patch.object(session, 'windows', return_value=[]):
            with self.assertRaises(OSError):
                session.show(Path(r'C:\a\Muse.Root.exe'), lambda app: True,
                             mock.Mock(side_effect=OSError))
        with mock.patch.object(session, 'windows', return_value=[]), \
             mock.patch.object(session, 'SHOW_TIMEOUT', .05), \
             mock.patch.object(session, 'POLL', .01):
            with self.assertRaises(OSError):
                session.show(Path(r'C:\a\Muse.Root.exe'), lambda app: True,
                             mock.Mock(return_value=FakeProcess(2)))

    def test_debounce_concurrent_click_and_uncertain_cooldown(self):
        clock = FakeClock()
        session_obj = Session(data=self.env.data, opener=mock.Mock(), popen=mock.Mock(), clock=clock)
        with mock.patch.object(session_obj, 'resolve', return_value=dict(tier='official', pid=1)) as resolve:
            first = session_obj.open({})
            second = session_obj.open({})
            self.assertEqual(first, second)
            self.assertEqual(resolve.call_count, 1)
            # Invalid config is still reported even while a success is debounced.
            with self.assertRaises(ValueError):
                session_obj.open(dict(session_url='file:///x'))
            clock.value += session.SUCCESS_DEBOUNCE + .1
            session_obj.open({})
            self.assertEqual(resolve.call_count, 2)
        # Concurrent click while the first resolve is in progress: one launch only.
        entered, release = threading.Event(), threading.Event()
        session_obj = Session(data=self.env.data, opener=mock.Mock(), popen=mock.Mock(), clock=FakeClock())
        def slow(config):
            entered.set()
            release.wait(2)
            return dict(tier='official', pid=1)
        with mock.patch.object(session_obj, 'resolve', side_effect=slow) as resolve:
            result = []
            thread = threading.Thread(target=lambda: result.append(session_obj.open({})))
            thread.start()
            self.assertTrue(entered.wait(2))
            with self.assertRaises(Uncertain):
                session_obj.open({})
            release.set()
            thread.join(3)
            self.assertEqual(result, [dict(tier='official', pid=1)])
            self.assertEqual(resolve.call_count, 1)
        # Accepted-but-unconfirmed: cooldown reports pending and does not relaunch.
        clock = FakeClock()
        session_obj = Session(data=self.env.data, opener=mock.Mock(), popen=mock.Mock(), clock=clock)
        with mock.patch.object(session_obj, 'resolve', side_effect=Uncertain) as resolve:
            with self.assertRaises(Uncertain):
                session_obj.open({})
            with self.assertRaises(Uncertain):
                session_obj.open({})
            self.assertEqual(resolve.call_count, 1)
            clock.value += session.UNCERTAIN_COOLDOWN + .1
            with self.assertRaises(Uncertain):
                session_obj.open({})
            self.assertEqual(resolve.call_count, 2)


if __name__ == '__main__':
    unittest.main()

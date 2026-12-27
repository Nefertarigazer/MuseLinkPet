"""Actions cross the existing script boundaries, never write the waiting bus."""
from datetime import datetime, timezone
from i18n import t
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import webbrowser

from .session import Session, Uncertain
from .watch import done_info, read, read_json

FLAGS = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
DETACH_FLAGS = (
    getattr(subprocess, 'DETACHED_PROCESS', 0)
    | getattr(subprocess, 'CREATE_NEW_PROCESS_GROUP', 0)
)
POWERSHELL = str(Path(os.environ.get('SystemRoot', 'C:/Windows')) /
                 'System32/WindowsPowerShell/v1.0/powershell.exe')


class ActionError(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code


class Actions:
    def __init__(self, tool, config=None, runner=subprocess.run, opener=webbrowser.open,
                 web_apps=None, popen=subprocess.Popen, session=None):
        self.tool = Path(tool)
        self.config = config or {}
        self._run = runner
        self._opener = opener
        self._popen = popen
        # One persistent Session: its lock/cooldown debounces repeat clicks.
        self._session = session or Session(opener=self._opener, popen=self._popen)

    def _script(self, script, *args):
        return self._run([POWERSHELL, '-NoProfile', '-NonInteractive', '-ExecutionPolicy',
                          'Bypass', '-File', str(script), *args], cwd=str(self.tool),
                         creationflags=FLAGS, timeout=10, capture_output=True,
                         encoding='utf-8', errors='replace')

    def _complete(self, req_id, kind, text):
        # JSON splatting avoids PowerShell's native empty-string/quote losses,
        # and keeps user text out of process command lines and shell source.
        with tempfile.TemporaryDirectory(prefix='muselink-pet-') as directory:
            directory = Path(directory)
            params = directory / 'args.json'
            params.write_text(json.dumps(dict(script=str(self.tool / 'Complete-MuseWait.ps1'),
                                            req_id=req_id, kind=kind, text=text)), encoding='utf-8')
            wrapper = directory / 'complete.ps1'
            wrapper.write_text("param([string]$ArgsFile)\n$ErrorActionPreference = 'Stop'\n"
                               "$p = [IO.File]::ReadAllText($ArgsFile, [Text.Encoding]::UTF8) | ConvertFrom-Json\n"
                               "& $p.script -ReqId $p.req_id -Kind $p.kind -Result $p.text\n"
                               "exit $LASTEXITCODE\n", encoding='ascii')
            result = self._script(wrapper, '-ArgsFile', str(params))
        if result.returncode == 3:
            raise ActionError('already_answered', t('pet.error.already_answered'))
        if result.returncode:
            raise ActionError('delivery_failed', t('pet.error.answer_delivery'))
        req, _, actual_kind = done_info(self.tool)
        return req == req_id and actual_kind == kind

    def _record_wait_history(self, req_id, kind, ask_text, answer):
        mailbox_dir = self.tool / 'mailbox'
        if not mailbox_dir.is_dir():
            return
        try:
            entry = dict(
                ts=datetime.now(timezone.utc).timestamp(),
                req_id=req_id,
                ask=str(ask_text or '').strip(),
                kind=kind,
                answer=str(answer or ''),
            )
            with (mailbox_dir / 'pet-history.jsonl').open('a', encoding='utf-8') as fh:
                fh.write(json.dumps(entry, ensure_ascii=False) + '\n')
        except OSError:
            pass

    def done(self, req_id):
        armed = read_json(self.tool / 'popup-armed.json')
        ask_text = armed.get('summary', '') if armed.get('req_id') == req_id else ''
        delivered = self._complete(req_id, 'pet_done', '')
        if delivered:
            self._record_wait_history(req_id, 'pet_done', ask_text, '')
        return {'delivered': delivered}

    def say(self, text, reply_to=None, thread='pet/chat'):
        if not isinstance(thread, str) or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.:/-]{0,127}', thread):
            raise ValueError('thread')
        if reply_to and reply_to == read(self.tool / 'popup-pending.txt'):
            armed = read_json(self.tool / 'popup-armed.json')
            ask_text = armed.get('summary', '') if armed.get('req_id') == reply_to else ''
            if not self._complete(reply_to, 'pet_typed', text):
                raise ActionError('stale_request', t('pet.error.stale_request'))
            self._record_wait_history(reply_to, 'pet_typed', ask_text, text)
            return dict(via='wait', req_id=reply_to)
        with tempfile.TemporaryDirectory(prefix='muselink-pet-') as directory:
            path = Path(directory) / 'text.txt'
            path.write_bytes(text.encode('utf-8'))
            result = self._script(self.tool / 'muse-call.ps1', '-Type', 'message', '-NoWait',
                                  '-As', 'pet', '-Thread', thread, '-TextFile', str(path))
        match = re.search(r'MUSE_CALL_POSTED req=([A-Za-z0-9_-]+)', result.stdout)
        if result.returncode or not match:
            raise ActionError('delivery_failed', t('pet.error.message_delivery'))
        return dict(via='bridge', req_id=match[1])

    def open_mailbox(self, thread=None):
        # Bound to the in-process controller by pet.app before any UI starts.
        raise ActionError('open_failed', t('pet.error.mailbox_open'))

    def open_session(self):
        """Open Muse in priority order: official Windows Muse app, genuinely
        installed Chrome Muse PWA, then pet.session_url (default
        https://muse.ai/) in the configured trusted browser/profile or the
        system default browser. Returns the resolved target summary; raises a
        localized ActionError with code invalid_config, pending or open_failed."""
        try:
            return self._session.open(self.config)
        except ValueError:
            raise ActionError('invalid_config', t('pet.error.invalid_config'))
        except Uncertain:
            raise ActionError('pending', t('pet.error.session_pending'))
        except (OSError, subprocess.SubprocessError):
            raise ActionError('open_failed', t('pet.error.open_failed'))

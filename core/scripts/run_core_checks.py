#!/usr/bin/env python3
"""Build, run the existing and native contracts, and measure real processes."""

import argparse
from contextlib import ExitStack, contextmanager
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import platform
import re
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
CORE = ROOT / "core"
EXT = ".exe" if os.name == "nt" else ""
BASE_TOOLS = {
    "act", "ask_user", "notify_user", "observe", "ping", "resolve", "seq", "shot",
    "uia_focus", "uia_focused", "uia_invoke", "uia_locate", "uia_read_text", "verify",
}


def run(command, *, env=None, cwd=ROOT, capture=False, **options):
    command = [os.fspath(arg) for arg in command]
    if not capture:
        print("+", subprocess.list2cmdline(command), flush=True)
    return subprocess.run(command, cwd=cwd, env=env, check=True, capture_output=capture,
                          encoding="utf-8", **options)


def build(directory, cmake_args, config="Release", sanitizer=False):
    flags = ["-DMUSELINK_BUILD_TESTS=ON", "-DCMAKE_BUILD_TYPE=" + config]
    if sanitizer:
        flags.append("-DMUSELINK_ENABLE_ASAN=ON")
    run(["cmake", "-S", CORE, "-B", directory, *cmake_args, *flags], timeout=240)
    run(["cmake", "--build", directory, "--config", config, "--parallel", "8"], timeout=360)
    env = None
    if sanitizer:
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                   UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
    run(["ctest", "--test-dir", directory, "-C", config, "--output-on-failure"],
        env=env, timeout=240)


def exe(directory, name):
    for parent in (directory / "Release", directory):
        binary = parent / (name + EXT)
        if binary.is_file():
            return binary
    raise FileNotFoundError(f"{name} is missing under {directory}")


def legacy_environment(shims):
    env = os.environ.copy()
    # Exercise the legacy Python writer independently of any local opt-in.
    env.pop("MUSELINK_MLINDEX_CORE_BIN", None)
    env["PYTHONIOENCODING"] = "utf-8"
    locations = [Path(sys.executable).parent]
    if os.name == "nt":
        git = shutil.which("git")
        if git:
            for parent in Path(git).resolve().parents:
                candidate = parent / "bin"
                if (candidate / "bash.exe").is_file():
                    locations.append(candidate)
                    break
    elif not shutil.which("python"):
        # Legacy shell fixtures invoke python even on distributions that
        # install only python3. Keep the alias local to this test run.
        (shims / "python").symlink_to(Path(sys.executable).resolve())
        locations.insert(0, shims)
    env["PATH"] = os.pathsep.join([*(str(path) for path in locations), env.get("PATH", "")])
    return env


def check_legacy(env):
    count = skips = 0
    suites = ["", "identity", "i18n", "threads"]
    if os.name == "nt":
        # These application suites use the Windows desktop runtime, PowerShell
        # and UI dependencies from pc/mailbox/requirements.txt.
        suites.extend(("explib", "mailbox", "pet", "plugin"))
    for suite in suites:
        root = str(Path("tests") / suite)
        command = [sys.executable, "-m", "unittest", "discover", "-s", root]
        if suite:
            command.extend(["-t", root])
        print("+", subprocess.list2cmdline(map(os.fspath, command)), flush=True)
        report = subprocess.run(command, cwd=ROOT, env=env, encoding="utf-8",
                                errors="replace", stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=180)
        print(report.stdout, end="")
        report.check_returncode()
        matches = re.findall(r"^Ran (\d+) tests? in ", report.stdout, re.MULTILINE)
        if not matches:
            raise RuntimeError(f"unittest did not report a count for {root}")
        count += int(matches[-1])
        match = re.search(r"^OK \(skipped=(\d+)\)", report.stdout, re.MULTILINE)
        skips += int(match[1]) if match else 0
    node = shutil.which("node", path=env["PATH"])
    if os.name == "nt":
        run(["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
             "-File", ROOT / "tests/check-syntax.ps1"], env=env, timeout=240)
    if node:
        for test in ("tests/mailbox-ui/model.test.mjs", "tests/pet-ui/brief.test.mjs",
                     "tests/pet-ui/model.test.mjs", "tests/pet/api.test.mjs"):
            run([node, "--test", test], env=env, timeout=60)
    return {"cases": count, "skipped": skips, "suites": [suite or "root" for suite in suites],
            "node_ui_tests": bool(node),
            "windows_syntax": os.name == "nt"}


def put(path, obj):
    path.write_text(json.dumps(obj, ensure_ascii=False), encoding="utf-8")


def unused_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def rpc(port, request, timeout=3):
    payload = json.dumps(request, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as sock:
        sock.sendall(payload + b"\n")
        with sock.makefile("rb") as stream:
            response = stream.readline(8 * 1024 * 1024 + 1)
    if not response.endswith(b"\n"):
        raise RuntimeError("executor response was interrupted")
    return json.loads(response)


@contextmanager
def host(command, root, port, tree=False):
    opts = {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}
    with (root / "host.stderr.log").open("w+b") as log:
        process = subprocess.Popen([os.fspath(arg) for arg in command], cwd=root, stdout=subprocess.DEVNULL,
                                   stderr=log, **opts)
        try:
            until = time.monotonic() + 20
            while time.monotonic() < until and process.poll() is None:
                try:
                    token = (root / "executor-token.txt").read_text(encoding="utf-8").strip()
                    response = rpc(port, {"kind": "ping", "token": token}, 0.35)
                    if response.get("ok") is True:
                        break
                except (OSError, RuntimeError, ValueError):
                    pass
                time.sleep(0.05)
            else:
                log.seek(0)
                details = log.read().decode("utf-8", "replace").strip()
                raise RuntimeError(f"executor did not start on its sandbox port: {details}")
            yield process, token
        finally:
            if process.poll() is None:
                if tree and os.name == "nt":
                    subprocess.run(["taskkill.exe", "/T", "/F", "/PID", str(process.pid)],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                   timeout=10, creationflags=subprocess.CREATE_NO_WINDOW)
                if process.poll() is None:
                    process.terminate()
                try:
                    process.wait(8)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(8)


def memory(pid):
    if os.name != "nt":
        with Path(f"/proc/{pid}/status").open(encoding="ascii") as status:
            for line in status:
                if line.startswith("VmRSS:"):
                    return {"rss_bytes": int(line.split()[1]) * 1024}
        raise RuntimeError("resident memory unavailable")
    import ctypes
    from ctypes import wintypes

    class Counters(ctypes.Structure):
        _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD)]
        _fields_ += [(field, ctypes.c_size_t) for field in (
            "PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage", "QuotaPagedPoolUsage",
            "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage", "PagefileUsage",
            "PeakPagefileUsage", "PrivateUsage",
        )]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    psapi = ctypes.WinDLL("psapi", use_last_error=True)
    kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    psapi.GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.POINTER(Counters), wintypes.DWORD]
    handle = kernel.OpenProcess(0x0400 | 0x0010, False, pid)
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        counters = Counters()
        counters.cb = ctypes.sizeof(counters)
        if not psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
            raise ctypes.WinError(ctypes.get_last_error())
        return {"working_set_bytes": counters.WorkingSetSize, "private_bytes": counters.PrivateUsage}
    finally:
        kernel.CloseHandle(handle)


def sample_memory(pid):
    samples = []
    for _ in range(5):
        samples.append(memory(pid))
        time.sleep(0.04)
    return {key: int(statistics.median(row[key] for row in samples)) for key in samples[0]}


def latency(samples):
    samples = sorted(samples)
    return {"count": len(samples), "p50_us": samples[(len(samples) - 1) * 50 // 100],
            "p99_us": samples[(len(samples) - 1) * 99 // 100]}


def compare_processes(build_dir):
    with tempfile.TemporaryDirectory(prefix="muselink-core-measure-") as work, ExitStack() as stack:
        workspace = Path(work)
        targets = {}
        for engine in ("python", "cpp17"):
            base = workspace / engine
            base.mkdir()
            shutil.copytree(ROOT / "pc/i18n", base / "i18n", ignore=shutil.ignore_patterns("__pycache__"))
            port = unused_port()
            put(base / "muselink.json", {"executor": {"port": port}})
            if engine == "python":
                script = shutil.copy2(ROOT / "pc/executor-host.py", base)
                command = [sys.executable, "-X", "utf8", script]
            else:
                command = [exe(build_dir, "executor-host"), "--tool-dir", base]
            process, token = stack.enter_context(host(command, base, port))
            targets[engine] = (process, token, port, base)
        results = {}
        for engine, (process, token, port, _) in targets.items():
            for kind in ("info", "ping"):
                if rpc(port, {"kind": kind, "token": token}).get("ok") is not True:
                    raise RuntimeError(f"{engine} failed its {kind} warmup")
            results[engine] = {"idle": sample_memory(process.pid)}
        pings = {engine: [] for engine in targets}
        for _ in range(1000):
            for engine, (_, token, port, _) in targets.items():
                start = time.perf_counter_ns()
                response = rpc(port, {"kind": "ping", "token": token})
                pings[engine].append((time.perf_counter_ns() - start) / 1000)
                if response.get("out") != "pong" or response.get("ok") is not True:
                    raise RuntimeError(f"{engine} failed a benchmark ping")
        for engine, (process, _, _, _) in targets.items():
            results[engine].update(after_1000=sample_memory(process.pid), ping=latency(pings[engine]))
        _, token, port, base = targets["cpp17"]
        check_mcp(base)
        check_clients(build_dir, base, port, token)
        return results


def mcp_exchange(base, agent):
    requests = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-06-18"}},
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
        {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
        {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
         "params": {"name": "ping" if agent == "codex" else "act", "arguments": {}}},
    ]
    cmd = [sys.executable, "-m", "plugin.mcp_server", "--agent", agent, "--tool-dir", base]
    result = run(cmd, cwd=base, env=dict(os.environ, PYTHONPATH=str(base)), capture=True,
                 input="".join(json.dumps(req) + "\n" for req in requests), timeout=30)
    return {line["id"]: line["result"] for line in map(json.loads, result.stdout.splitlines())}


def check_mcp(base):
    shutil.copytree(ROOT / "pc/plugin", base / "plugin", ignore=shutil.ignore_patterns("__pycache__"))
    (base / "identities").mkdir()
    put(base / "identities/codex.json", {"agent_id": "codex", "v": 1, "revoked": False})
    registered = mcp_exchange(base, "codex")
    if {item["name"] for item in registered[2]["tools"]} != BASE_TOOLS or registered[3]["isError"]:
        raise RuntimeError("registered 14-tool MCP contract failed against the native executor")
    unregistered = mcp_exchange(base, "guest")
    listed = unregistered[2]["tools"]
    body = json.loads(unregistered[3]["content"][0]["text"])
    if any(not item["annotations"]["readOnlyHint"] for item in listed) or body.get("error") != "UNREGISTERED_AGENT":
        raise RuntimeError("unregistered MCP authorization gate failed")
    print("MCP: 14 base tools, native ping and unregistered authorization passed", flush=True)


def check_clients(build_dir, base, port, token):
    client = exe(build_dir, "executor-call")
    native = run([client, "--tool-dir", base, "-"], capture=True,
                 input='{"kind":"info"}\n', timeout=10)
    info = json.loads(native.stdout)
    if info.get("locale") != json.loads(info["out"])["locale"]:
        raise RuntimeError("info locale parity failed")
    script = shutil.copy2(ROOT / "pc/executor-call.py", base)
    fallback = run([sys.executable, script, "-"], capture=True,
                   input='{"kind":"ping"}\n', timeout=10)
    if json.loads(fallback.stdout)["out"] != "pong":
        raise RuntimeError("legacy client could not talk to the native host")
    phrase = "\u7070\u5ea6\u53d1\u7248"
    if not rpc(port, {"kind": "phase", "token": token, "text": phrase})["ok"]:
        raise RuntimeError("native phase request failed")
    events = [json.loads(line) for line in (base / "executor-events.jsonl").read_text(encoding="utf-8").splitlines()]
    if not any(ev.get("type") == "phase" and ev.get("text") == phrase and not ev.get("job") for ev in events):
        raise RuntimeError("desktop pet phase event parity failed")
    print("Executor: old and new client, locale and pet event contracts passed", flush=True)


def check_identity(build_dir, env):
    sys.path.insert(0, str(ROOT / "vm"))
    try:
        from muselink_id import envelope
        from muselink_id.registry import Registry
        from muselink_id.store import Store
    finally:
        sys.path.pop(0)
    with tempfile.TemporaryDirectory(prefix="muselink-core-identity-") as work:
        root = Path(work)
        policy = json.loads((ROOT / "config/muselink.site.example.json").read_text(encoding="utf-8"))["policy"]
        put(root / "policy.json", policy)
        settings = dict(env, MUSELINK_ID_HOME=str(root / "identity"), ML_BRIDGE_HOME=str(root / "bridge"),
                        MUSELINK_POLICY=str(root / "policy.json"))
        previous_umask = os.umask(0o077)
        try:
            store = Store(settings["MUSELINK_ID_HOME"], settings["ML_BRIDGE_HOME"]).open()
            now = int(time.time())
            key_id, key = Registry(store).add("codex", "whitelist", {},
                {"popup_req": "popup_fixture", "answer": "ok", "at": now}, now)
        finally:
            os.umask(previous_umask)
        binary = exe(build_dir, "muselink-id-core")
        request_id = "codex_interop"
        inner = {"req_id": request_id, "agent_id": "codex", "type": "message", "ts": now,
                 "text": "temporary fixture", "payload": {}, "reply_protocol": 3}
        draft, reply = root / "request.json", root / "reply.json"
        put(draft, envelope.new_request_envelope("codex", key_id, key, inner))
        cmd = [binary]
        # On Linux also exercise the actual native selection in the VM wrapper.
        if os.name != "nt":
            config = root / "muselink.env"
            config.write_text("PC_HOST=localhost\nPC_USER=fixture\nPC_TOOL_DIR=/fixture\n",
                              encoding="ascii")
            settings.update(MUSELINK_CONFIG=str(config), MUSELINK_HOME=str(root),
                            MUSELINK_ID_CORE_BIN=str(binary), MUSELINK_ID_ENGINE="native")
            cmd = ["bash", ROOT / "vm/muselink-id.sh"]

        def request(*args):
            return json.loads(run([*cmd, *args], env=settings, capture=True, timeout=10).stdout)

        if request("route", draft, request_id)["route"] != "inbox":
            raise RuntimeError("native router did not accept Python-signed input")
        if request("route", draft, request_id)["route"] != "duplicate":
            raise RuntimeError("native replay classification failed")
        put(draft, {"req_id": request_id, "agent_id": "other", "seq": 1, "final": True, "status": "ok",
                    "replied_at": "2026-11-12T09:16:00Z", "reply_protocol": 3, "text": "verified",
                    "from": "muse"})
        if not request("sign-reply", draft, reply)["ok"]:
            raise RuntimeError("native reply signing failed")
        signed = json.loads(reply.read_text(encoding="utf-8"))
        if envelope.verify_reply(signed, key, request_id, "codex", 1)["text"] != "verified":
            raise RuntimeError("Python could not verify native reply")
        if not request("recover")["ok"]:
            raise RuntimeError("native recovery CLI failed")
        vectors = run([binary, "verify-vectors", ROOT / "spec/test-vectors/identity.json"],
                      env=settings, capture=True, timeout=10)
        if json.loads(vectors.stdout)["verified"] != 5:
            raise RuntimeError("identity CLI did not verify all vectors")
    print("Identity: Python registry and request, native route and reply, Python verification passed", flush=True)


def check_index(build_dir, env):
    sys.path.insert(0, str(ROOT / "pc"))
    try:
        from mlindex import indexer, query
    finally:
        sys.path.pop(0)
    with tempfile.TemporaryDirectory(prefix="muselink-core-index-") as work:
        root = Path(work)
        (root / "sent").mkdir()
        db = root / "index/threads.sqlite"
        binary = exe(build_dir, "mlindex-core")

        def add(req_id, body):
            put(root / "sent" / (req_id + ".json"),
                {"req_id": req_id, "from": "codex-legion", "type": "message", "text": body})

        add("index_first", "fixture for the native writer")
        with patch.dict(os.environ, MUSELINK_MLINDEX_CORE_BIN="python"):
            indexer.rebuild(root, db)
        with patch.dict(os.environ, MUSELINK_MLINDEX_CORE_BIN=str(binary)):
            upgraded = indexer.sync(root, db)
        if upgraded["files"] != 1 or query.list_threads(db)[0]["id"] != "codex/chat":
            raise RuntimeError("native writer or Python mailbox reader compatibility failed")
        if query.search(db, "native writer")[0]["message_id"] != "index_first":
            raise RuntimeError("Python FTS search on the native index failed")
        add("index_second", "fixture for the Python fallback writer")
        with patch.dict(os.environ, MUSELINK_MLINDEX_CORE_BIN="python"):
            indexer.sync(root, db)
        native = [binary, "--root", root]
        data = json.loads(run([*native, "search", "fallback writer"], env=env, capture=True, timeout=10).stdout)
        if data["results"][0]["msg_key"] != "index_second":
            raise RuntimeError("native FTS search on the Python fallback index failed")
        with patch.dict(os.environ, MUSELINK_MLINDEX_CORE_BIN=str(binary)):
            indexer.sync(root, db)
        verified = run([*native, "verify", "--all"], env=env, capture=True, timeout=10)
        if json.loads(verified.stdout)["matched"] != 2:
            raise RuntimeError("native source verification failed after fallback")
    print("Index: old and new writers and readers shared the mailbox cache successfully", flush=True)


def write_shell(path, body):
    path.write_bytes(("#!/usr/bin/env bash\n" + body).encode("utf-8"))
    path.chmod(0o700)


def check_vm_executor(env):
    bash = shutil.which("bash", path=env["PATH"])
    if not bash:
        raise RuntimeError("bash is required to test the VM dispatch")
    with tempfile.TemporaryDirectory(prefix="muselink-core-shell-") as work:
        root = Path(work)
        (root / "lib").mkdir()
        (root / "bin").mkdir()
        shutil.copy2(ROOT / "vm/executor.sh", root)
        write_shell(root / "pc-master.sh", "exit 0\n")
        write_shell(root / "lib/muselink-common.sh", r"""
ML_VM_DIR="$(cd "$(dirname "$(dirname "${BASH_SOURCE[0]}")")" && pwd)"
ML_SSH_OPTS=()
ML_TARGET=fixture
PC_PYTHON=python
PC_TOOL_DIR='C:\Muse Fixture'
export PATH="$ML_VM_DIR/bin:$PATH"
ml_pc_path() { printf '%s\\%s' "$PC_TOOL_DIR" "$1"; }
ml_ssh() { "$ML_VM_DIR/bin/ssh" "$ML_TARGET" "$@"; }
timeout() {
    [[ "$1" -gt 0 && "$2" == ssh ]] || return 3
    shift 2
    "$ML_VM_DIR/bin/ssh" "$@"
}
""")
        if os.name == "nt":
            write_shell(root / "bin/python3", 'exec python "$@"\n')
        write_shell(root / "bin/ssh", r"""
command="${@: -1}"
if [[ "$command" == *'if exist'* ]]; then
    [ "${NATIVE_PRESENT:-}" = yes ] && printf 'ML_EXECUTOR_NATIVE\r\n'
    exit 0
fi
mode=argv
if [[ "$command" == *' -' ]]; then
    mode=stdin
    body="$(cat)"
    [ "${#body}" -gt 5250 ] || exit 3
fi
case "$command" in
    *executor-call.exe*'--tool-dir'*) engine=native ;;
    *executor-call.py*) engine=python ;;
    *) exit 3 ;;
esac
printf '{"ok":true,"out":"%s:%s"}\n' "$engine" "$mode"
""")
        sandbox = dict(env, PATH=str(root / "bin") + os.pathsep + env["PATH"],
                       PC_EXECUTOR_CALL_EXE=r"E:\Muse Sandbox\executor-call.exe")
        cases = [
            ("yes", {"kind": "ping"}, "native:argv"),
            ("yes", {"kind": "phase", "text": "x" * 5500}, "native:stdin"),
            ("no", {"kind": "ping"}, "python:argv"),
        ]
        for present, payload, expected in cases:
            reply = run([bash, root / "executor.sh", "raw", json.dumps(payload)], cwd=root,
                        env=dict(sandbox, NATIVE_PRESENT=present), capture=True, timeout=30)
            if json.loads(reply.stdout)["out"] != expected:
                raise RuntimeError("VM native dispatch or fallback contract failed")
    print("VM executor: native argv/stdin paths and missing-binary fallback passed", flush=True)


def check_windows_launcher(build_dir):
    if os.name != "nt":
        return
    import base64

    check_acl = """
$ErrorActionPreference = 'Stop'
$acl = [IO.File]::GetAccessControl($env:MLCORE_ACL_TEST_PATH)
$identity = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$rules = $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])
$sids = @()
foreach ($rule in $rules) {
    if ($rule.IsInherited -or $rule.AccessControlType -ne 'Allow') { exit 1 }
    $sids += $rule.IdentityReference.Value
}
if ($rules.Count -ne 2 -or $identity -notin $sids -or 'S-1-5-18' -notin $sids) { exit 1 }
"""
    encoded = base64.b64encode(check_acl.encode("utf-16le")).decode("ascii")
    with tempfile.TemporaryDirectory(prefix="muselink-core-launcher-") as work:
        for expected in ("cpp17", "python"):
            root = Path(work) / expected
            root.mkdir()
            for name in ("executor-host-run.ps1", "muselink-common.ps1", "executor-host.py"):
                shutil.copy2(ROOT / "pc" / name, root)
            shutil.copytree(ROOT / "pc/i18n", root / "i18n", ignore=shutil.ignore_patterns("__pycache__"))
            port = unused_port()
            put(root / "muselink.json", {"executor": {"port": port, "python": sys.executable}})
            if expected == "cpp17":
                shutil.copy2(exe(build_dir, "executor-host"), root / "executor-host.exe")
            args = ["powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                    "-File", root / "executor-host-run.ps1"]
            with patch.dict(os.environ, MUSELINK_EXECUTOR_ENGINE="native"):
                with host(args, root, port, tree=True) as (_, token):
                    settings = rpc(port, {"kind": "info", "token": token})
                    if not settings.get("ok") or json.loads(settings["out"]).get("engine", "python") != expected:
                        raise RuntimeError("PowerShell executor selection or fallback failed")
                    if expected == "cpp17":
                        run(["powershell.exe", "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded],
                            env=dict(os.environ, MLCORE_ACL_TEST_PATH=str(root / "executor-token.txt")),
                            capture=True, timeout=15)
    print("Windows launcher: C++ preference, Python fallback and token DACL passed", flush=True)


def print_comparison(results):
    available = results["cpp17"]["idle"]
    measure = "working_set_bytes" if "working_set_bytes" in available else "rss_bytes"
    label = "Working set" if "working_set_bytes" in available else "RSS"
    print(f"| Host | Idle {label} MiB | After 1,000 MiB | Ping P50 us | Ping P99 us |")
    print("| --- | ---: | ---: | ---: | ---: |")
    for name, row in results.items():
        print(f"| {name} | {row['idle'][measure] / 2**20:.2f} |"
              f" {row['after_1000'][measure] / 2**20:.2f} | {row['ping']['p50_us']:.2f} |"
              f" {row['ping']['p99_us']:.2f} |")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=CORE / "build")
    parser.add_argument("--asan-build-dir", type=Path)
    parser.add_argument("--cmake-arg", action="append", default=[])
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    build_dir = args.build_dir.resolve()
    build(build_dir, args.cmake_arg)
    with tempfile.TemporaryDirectory(prefix="muselink-core-shims-") as shims:
        env = legacy_environment(Path(shims))
        regression = check_legacy(env)
        if sys.platform.startswith("linux"):
            asan_dir = (args.asan_build_dir or build_dir / "asan").resolve()
            build(asan_dir, args.cmake_arg, config="Debug", sanitizer=True)
        check_vm_executor(env)
        check_identity(build_dir, env)
        check_index(build_dir, env)
        check_windows_launcher(build_dir)
    hosts = compare_processes(build_dir)
    bench = run([exe(build_dir, "bench_host_and_index")], capture=True, timeout=120)
    report = {
        "platform": platform.platform(), "python": platform.python_version(),
        "measured_at_utc": datetime.now(timezone.utc).isoformat(),
        "regression": regression, "host_processes": hosts, "native_benchmarks": json.loads(bench.stdout),
    }
    report_path = (args.report or build_dir / "core-checks-results.json").resolve()
    report_path.parent.mkdir(parents=True, exist_ok=True)
    put(report_path, report)
    print_comparison(hosts)
    print("Full results:", report_path)


if __name__ == "__main__":
    # Redirected Windows Python output otherwise inherits the active ANSI page.
    sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    sys.stderr.reconfigure(encoding="utf-8", errors="backslashreplace")
    main()

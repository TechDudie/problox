#!/usr/bin/env python3
"""Codemagic-side lifecycle of a repository-scoped, single-job macOS runner."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import time
from pathlib import Path
from urllib.request import urlopen

from ci_api import REPOSITORY, ApiError, GitHub

STATE_NAME = "state.json"
RESULT_NAME = "result.json"
IDLE_SECONDS = 300
MAX_SECONDS = 1200
ENVIRONMENT_KEYS = {"PATH", "HOME", "USER", "LOGNAME", "SHELL", "TMPDIR",
                    "LANG", "LC_ALL", "DEVELOPER_DIR", "SDKROOT"}


def atomic_json(path, value):
    temporary = path.with_suffix(f".tmp-{os.getpid()}")
    temporary.write_text(json.dumps(value), encoding="utf-8")
    temporary.chmod(0o600)
    temporary.replace(path)


def load_state(directory):
    return json.loads((directory / STATE_NAME).read_text(encoding="utf-8"))


def clean_environment():
    return {key: value for key, value in os.environ.items() if key in ENVIRONMENT_KEYS}


def redact(text, secrets=()):
    for secret in secrets:
        if secret:
            text = text.replace(secret, "[REDACTED]")
    text = re.sub(r"\b(?:gh[pousr]_[A-Za-z0-9_]+|github_pat_[A-Za-z0-9_]+)\b", "[REDACTED]", text)
    text = re.sub(r"(?i)(Bearer\s+)[A-Za-z0-9._~+/=-]+", r"\1[REDACTED]", text)
    text = re.sub(r"\beyJ[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\b", "[REDACTED]", text)
    return text


def checked(command, directory, log, secrets=()):
    result = subprocess.run(command, cwd=directory, env=clean_environment(),
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=120, check=False)
    log.write_text(redact(result.stdout, secrets), encoding="utf-8")
    if result.returncode:
        raise RuntimeError(f"Runner setup failed (exit {result.returncode}); see redacted diagnostics")


def download_runner(directory, gh=None):
    # Authenticated metadata requests avoid the shared VM egress IP's small
    # anonymous GitHub API quota. The archive download itself needs no PAT.
    release = (gh or GitHub()).request("GET", "/repos/actions/runner/releases/latest", retry=True)
    version = release.get("tag_name", "")
    if not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+", version):
        raise RuntimeError("Invalid official runner release")
    name = f"actions-runner-osx-arm64-{version[1:]}.tar.gz"
    asset = next((a for a in release["assets"] if a["name"] == name), None)
    digest = asset.get("digest", "") if asset else ""
    if not re.fullmatch(r"sha256:[a-f0-9]{64}", digest or ""):
        raise RuntimeError("Official runner asset has no SHA-256 digest")
    package = directory / "runner.tar.gz"
    url = f"https://github.com/actions/runner/releases/download/{version}/{name}"
    checksum = hashlib.sha256()
    with urlopen(url, timeout=30) as response, package.open("wb") as target:
        if not response.url.startswith("https://"):
            raise RuntimeError("Runner download redirected away from HTTPS")
        for chunk in iter(lambda: response.read(1024 * 1024), b""):
            target.write(chunk)
            checksum.update(chunk)
    if checksum.hexdigest() != digest.removeprefix("sha256:"):
        raise RuntimeError("Runner download failed SHA-256 verification")
    runner = directory / "runner"
    runner.mkdir()
    with tarfile.open(package, "r:gz") as archive:
        # Supported by Codemagic's Python 3.12; rejects traversal and unsafe links.
        archive.extractall(runner, filter="data")
    package.unlink()
    return runner


def find_runner(gh, name, *, deadline=None):
    return next((runner for runner in gh.paginated(f"/repos/{REPOSITORY}/actions/runners", "runners",
                                                   deadline=deadline)
                 if runner["name"] == name), None)


def runner_id_from_settings(path):
    # GitHub's .NET settings writer includes a UTF-8 byte-order mark.
    value = json.loads(path.read_text(encoding="utf-8-sig")).get("agentId")
    if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
        raise RuntimeError("Runner settings contain an invalid registration ID")
    return value


def stop_group(pid):
    if not pid:
        return
    try:
        os.killpg(pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    # Give the listener a chance to finish its own cleanup before forcing exit.
    for _ in range(10):
        try:
            os.killpg(pid, 0)
        except ProcessLookupError:
            return
        time.sleep(0.5)
    try:
        os.killpg(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def cleanup(directory):
    if not (directory / STATE_NAME).exists():
        return
    state = load_state(directory)
    if state.get("cleaned"):
        return
    stop_group(state.get("worker_pid"))
    listener_state = directory / "listener.json"
    if listener_state.exists():
        stop_group(json.loads(listener_state.read_text(encoding="utf-8"))["pid"])
    token = os.environ.get("GHA_RUNNER_PAT", "")
    failure = None
    if token:
        gh = GitHub(token)
        try:
            runner_id = state.get("runner_id")
            if not runner_id:
                runner = find_runner(gh, state["name"])
                runner_id = runner["id"] if runner else None
            if runner_id:
                try:
                    gh.request("DELETE", f"/repos/{REPOSITORY}/actions/runners/{runner_id}", retry=True)
                except ApiError as exc:
                    if exc.status != 404:
                        raise
        except (ApiError, TimeoutError, RuntimeError) as exc:
            failure = exc
    else:
        failure = RuntimeError("GHA_RUNNER_PAT is missing during runner cleanup")
    runner_dir = directory / "runner"
    logs = directory / "logs"
    logs.mkdir(exist_ok=True)
    for source in (runner_dir / "_diag").glob("*.log"):
        (logs / source.name).write_text(redact(source.read_text(encoding="utf-8", errors="replace"),
                                              [token]), encoding="utf-8")
    for source in logs.glob("*.log"):
        source.write_text(redact(source.read_text(encoding="utf-8", errors="replace"), [token]), encoding="utf-8")
    # Keep diagnostics, but discard runner credentials and the checked-out workspace.
    if runner_dir.exists():
        shutil.rmtree(runner_dir)
    if failure:
        raise failure
    state["cleaned"] = True
    atomic_json(directory / STATE_NAME, state)


def bootstrap(directory):
    if platform.system() != "Darwin" or platform.machine().lower() != "arm64":
        raise RuntimeError("This runner requires an ARM64 macOS machine")
    if os.environ.get("CM_BRANCH") != "main" or os.environ.get("GHA_REPOSITORY") != REPOSITORY:
        raise RuntimeError("Only the configured repository's main branch may provision a runner")
    run_id, attempt = os.environ.get("GHA_RUN_ID", ""), os.environ.get("GHA_RUN_ATTEMPT", "")
    sha = os.environ.get("GHA_HEAD_SHA", "")
    if not re.fullmatch(r"[1-9][0-9]*", run_id) or not re.fullmatch(r"[1-9][0-9]*", attempt):
        raise RuntimeError("Invalid GitHub run metadata")
    if not re.fullmatch(r"[a-f0-9]{40}", sha):
        raise RuntimeError("Invalid GitHub source SHA")
    token = os.environ.get("GHA_RUNNER_PAT", "")
    if not token:
        raise RuntimeError("Missing encrypted GHA_RUNNER_PAT from group gha_runner")
    directory.mkdir(mode=0o700, parents=True, exist_ok=False)
    logs = directory / "logs"
    logs.mkdir(mode=0o700)
    label = f"problox-cm-{run_id}-{attempt}"
    state = {"name": label, "created_at": time.time()}
    atomic_json(directory / STATE_NAME, state)
    try:
        gh = GitHub(token)
        runner = download_runner(directory, gh)
        registration = gh.request("POST", f"/repos/{REPOSITORY}/actions/runners/registration-token")["token"]
        checked([str(runner / "config.sh"), "--unattended", "--ephemeral",
                 "--url", f"https://github.com/{REPOSITORY}", "--token", registration,
                 "--name", label, "--labels", f"codemagic,{label}", "--work", "_work"],
                runner, logs / "configuration.log", [token, registration])
        # Recover the ID even if startup fails before the next API poll.
        state["runner_id"] = runner_id_from_settings(runner / ".runner")
        atomic_json(directory / STATE_NAME, state)
        with (logs / "worker.log").open("w", encoding="utf-8") as worker_log:
            process = subprocess.Popen([sys.executable, str(Path(__file__).resolve()), "worker",
                                        "--state-dir", str(directory)], stdin=subprocess.DEVNULL,
                                       stdout=worker_log, stderr=subprocess.STDOUT,
                                       env=clean_environment(), start_new_session=True)
        # The worker only writes its listener PID to a separate file, avoiding
        # a race when bootstrap persists the detached worker's PID.
        state["worker_pid"] = process.pid
        atomic_json(directory / STATE_NAME, state)
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            if process.poll() is not None:
                raise RuntimeError("Runner listener exited before readiness")
            item = find_runner(gh, label, deadline=deadline)
            if item and item["status"] == "online":
                print(f"Ephemeral runner {label} is online for source {sha}")
                return
            time.sleep(3)
        raise TimeoutError("Runner listener did not connect within two minutes")
    except BaseException:
        try:
            cleanup(directory)
        except (ApiError, RuntimeError, TimeoutError):
            print("Runner cleanup could not be confirmed")
        raise


def worker(directory):
    """Detached process with no Codemagic secrets; enforces idle/total deadlines."""
    runner = directory / "runner"
    code, reason = 1, "Listener failed"
    process = None
    stopped = False

    def request_stop(_signum, _frame):
        nonlocal stopped
        stopped = True

    signal.signal(signal.SIGTERM, request_stop)
    signal.signal(signal.SIGINT, request_stop)
    console = directory / "logs" / "listener.log"
    start = time.monotonic()
    active = False
    try:
        with console.open("w", encoding="utf-8") as listener_log:
            process = subprocess.Popen([str(runner / "run.sh")], cwd=runner,
                                       env=clean_environment(), stdin=subprocess.DEVNULL,
                                       stdout=listener_log, stderr=subprocess.STDOUT,
                                       start_new_session=True)
            atomic_json(directory / "listener.json", {"pid": process.pid})
            while process.poll() is None:
                active = active or "Running job:" in console.read_text(encoding="utf-8", errors="replace")
                elapsed = time.monotonic() - start
                if stopped or elapsed >= MAX_SECONDS or (not active and elapsed >= IDLE_SECONDS):
                    reason = "Canceled" if stopped else "Runner total timeout" if active else "Runner idle timeout"
                    code = 124
                    break
                time.sleep(1)
            else:
                code, reason = process.returncode, "Runner exited"
    finally:
        if process:
            stop_group(process.pid)
            process.wait(timeout=10)
        atomic_json(directory / RESULT_NAME, {"code": code, "reason": reason})
    return code


def serve(directory):
    deadline = time.monotonic() + MAX_SECONDS + 30
    try:
        while time.monotonic() < deadline:
            result = directory / RESULT_NAME
            if result.exists():
                data = json.loads(result.read_text(encoding="utf-8"))
                if data["code"]:
                    raise RuntimeError(data["reason"])
                print("Single GitHub job completed; removing runner credentials")
                return
            time.sleep(2)
        raise TimeoutError("Runner supervisor deadline expired")
    finally:
        cleanup(directory)


def interrupt(_signum, _frame):
    raise InterruptedError("Codemagic build canceled")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("bootstrap", "serve", "worker", "cleanup"))
    parser.add_argument("--state-dir", type=Path, default=Path(".gha-runner"))
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, interrupt)
    signal.signal(signal.SIGINT, interrupt)
    directory = args.state_dir.resolve()
    # Only ever remove files inside this build's dedicated .gha-runner directory.
    if directory.name != ".gha-runner":
        parser.error("state directory must be named .gha-runner")
    try:
        result = globals()[args.command](directory)
        return result or 0
    except (ApiError, RuntimeError, TimeoutError, InterruptedError, KeyError, ValueError, OSError) as exc:
        message = redact(str(exc), [os.environ.get("GHA_RUNNER_PAT", "")])
        logs = directory / "logs"
        logs.mkdir(parents=True, exist_ok=True)
        (logs / f"{args.command}-error.log").write_text(message + "\n", encoding="utf-8")
        print(message)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

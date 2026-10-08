#!/usr/bin/env python3
"""GitHub-side provisioning, watchdog and cleanup of one Codemagic build."""
from __future__ import annotations

import argparse
import json
import os
import re
import signal
import time
from io import BytesIO
from pathlib import Path
from urllib.request import urlopen
from zipfile import BadZipFile, ZipFile

from ci_api import REPOSITORY, TERMINAL, ApiError, Codemagic, GitHub, JsonApi

BOOTSTRAP_ACTION = "Bootstrap GitHub runner"
STARTUP_SECONDS = 600
QUEUE_SECONDS = 300
WATCHDOG_SECONDS = 1200
RELEASE_PATTERN = r"version-[a-f0-9]{16}"
ID_PATTERN = r"[a-f0-9]{24}"


def output(key, value):
    with Path(os.environ["GITHUB_OUTPUT"]).open("a", encoding="utf-8") as target:
        target.write(f"{key}={str(value).replace(chr(10), ' ').replace(chr(13), ' ')}\n")


def summary(message):
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with Path(os.environ["GITHUB_STEP_SUMMARY"]).open("a", encoding="utf-8") as target:
            target.write(message + "\n\n")


def warning(message):
    print("::warning::" + message.replace("%", "%25").replace("\n", "%0A").replace("\r", "%0D"))


def runner_label(run_id, attempt):
    if not re.fullmatch(r"[1-9][0-9]*", run_id) or not re.fullmatch(r"[1-9][0-9]*", attempt):
        raise ValueError("Invalid GitHub run ID or attempt")
    return f"problox-cm-{run_id}-{attempt}"


def build_matrix(label=None):
    include = [{"provider": "github", "runner": ["macos-15"]}]
    if label:
        include.append({"provider": "codemagic",
                        "runner": ["self-hosted", "macOS", "ARM64", "codemagic", label]})
    return json.dumps({"include": include}, separators=(",", ":"))


def resolve_release():
    data = JsonApi("https://clientsettingscdn.roblox.com", "Roblox").request(
        "GET", "/v2/client-version/MacPlayer", retry=True, deadline=time.monotonic() + 60)
    release = data.get("clientVersionUpload", "")
    if not re.fullmatch(RELEASE_PATTERN, release):
        raise RuntimeError("Roblox returned an invalid player release")
    return release


def wait_ready(cm, build_id, deadline):
    while time.monotonic() < deadline:
        try:
            status = cm.build(build_id, deadline=deadline)["status"]
            if status in TERMINAL:
                raise RuntimeError(f"Codemagic ended before runner readiness ({status})")
            for action in cm.actions(build_id, deadline=deadline):
                if action["name"] == BOOTSTRAP_ACTION:
                    if action.get("status") == "success":
                        return
                    if action.get("status") in {"failed", "canceled", "skipped"}:
                        raise RuntimeError("Codemagic runner bootstrap failed")
        except ApiError as exc:
            # A newly accepted v3 build may not be visible immediately.
            if exc.status != 404:
                raise
        time.sleep(min(5, max(0, deadline - time.monotonic())))
    raise TimeoutError("Codemagic runner did not become ready within 10 minutes")


def startup_diagnostics(cm, build_id):
    """Forward only our redacted bootstrap logs, never API bodies or signed URLs."""
    deadline = time.monotonic() + 30
    try:
        while time.monotonic() < deadline:
            build = cm.build(build_id, deadline=deadline)
            if build.get("artifacts") or build["status"] in TERMINAL:
                break
            time.sleep(3)
        for artifact in build.get("artifacts", []):
            url = artifact["short_lived_download_url"]
            if not url.startswith("https://") or artifact["size_in_bytes"] > 8 * 1024 * 1024:
                continue
            with urlopen(url, timeout=10) as response:
                data = response.read(8 * 1024 * 1024 + 1)
            if len(data) > 8 * 1024 * 1024:
                continue
            if artifact["name"].endswith(".zip"):
                with ZipFile(BytesIO(data)) as archive:
                    for name in archive.namelist():
                        if Path(name).name in {"bootstrap-error.log", "configuration.log"}:
                            with archive.open(name) as source:
                                print_diagnostic(source.read(16384).decode("utf-8", errors="replace"))
            elif Path(artifact["name"]).name in {"bootstrap-error.log", "configuration.log"}:
                print_diagnostic(data[:16384].decode("utf-8", errors="replace"))
    except (ApiError, TimeoutError, RuntimeError, KeyError, OSError, BadZipFile):
        warning("Redacted Codemagic startup diagnostics could not be retrieved; see its build page.")


def print_diagnostic(message):
    token = os.environ.get("CODEMAGIC_API_TOKEN", "")
    if token:
        message = message.replace(token, "[REDACTED]")
    for line in message.splitlines():
        print("Codemagic bootstrap: " + line)


def prepare():
    attempt = os.environ["GITHUB_RUN_ATTEMPT"]
    label = runner_label(os.environ["GITHUB_RUN_ID"], attempt)
    output("attempt", attempt)
    output("ready", "false")
    output("build_id", "")
    output("matrix", build_matrix())
    release = resolve_release()
    output("release", release)
    summary(f"Source: `{os.environ['GITHUB_SHA']}`  \nRoblox release: `{release}`")
    if os.environ["GITHUB_REF"] != "refs/heads/main" or os.environ["GITHUB_REPOSITORY"] != REPOSITORY:
        summary("GitHub runner only: Codemagic is enabled for this repository's `main` branch.")
        return
    token = os.environ.get("CODEMAGIC_API_TOKEN", "")
    app_id = os.environ.get("CODEMAGIC_APP_ID", "")
    if not token or not re.fullmatch(ID_PATTERN, app_id):
        reason = "Set CODEMAGIC_API_TOKEN and a valid CODEMAGIC_APP_ID to enable the second runner."
        warning(reason)
        summary("**GitHub-only fallback:** " + reason)
        return
    cm, build_id = Codemagic(token), None
    try:
        deadline = time.monotonic() + STARTUP_SECONDS
        response = cm.request("POST", f"/apps/{app_id}/builds", {
            "workflow_id": "gha-runner", "branch": "main", "instance_type": "mac_mini_m2",
            "ssh_access_enabled": False, "labels": [label],
            "environment": {"groups": ["gha_runner"], "variables": {
                "GHA_REPOSITORY": REPOSITORY, "GHA_RUN_ID": os.environ["GITHUB_RUN_ID"],
                "GHA_RUN_ATTEMPT": attempt, "GHA_HEAD_SHA": os.environ["GITHUB_SHA"],
            }},
        }, deadline=deadline)  # A build-creating POST is never retried.
        build_id = response["data"]["id"]
        if not isinstance(build_id, str) or not re.fullmatch(ID_PATTERN, build_id):
            raise RuntimeError("Codemagic returned an invalid build ID")
        output("build_id", build_id)
        print(f"Codemagic build: https://codemagic.io/app/{app_id}/build/{build_id}", flush=True)
        summary(f"[Codemagic build](https://codemagic.io/app/{app_id}/build/{build_id})")
        wait_ready(cm, build_id, deadline)
    except (ApiError, TimeoutError, RuntimeError, KeyError, TypeError) as exc:
        if build_id and isinstance(build_id, str) and re.fullmatch(ID_PATTERN, build_id):
            startup_diagnostics(cm, build_id)
            cancel_safely(cm, build_id)
        reason = str(exc) if not isinstance(exc, (KeyError, TypeError)) else "Unexpected Codemagic response"
        warning("Codemagic unavailable; using GitHub only. " + reason)
        summary("**GitHub-only fallback:** " + reason)
        return
    except (KeyboardInterrupt, InterruptedError):
        if build_id:
            cancel_safely(cm, build_id)
        raise
    output("matrix", build_matrix(label))
    output("ready", "true")
    summary(f"Both runners are ready. Codemagic label: `{label}`.")


def cancel_safely(cm, build_id):
    try:
        cm.cancel(build_id)
    except (ApiError, TimeoutError, RuntimeError):
        warning("Codemagic cancellation could not be confirmed; its hard timeout remains active.")


def watch_jobs(cm, gh, build_id, run_id, attempt):
    deadline = time.monotonic() + WATCHDOG_SECONDS
    queue_deadline = time.monotonic() + QUEUE_SECONDS
    api_failure_since = None
    while time.monotonic() < deadline:
        poll_started = time.monotonic()
        poll_deadline = min(deadline, poll_started + 30)
        try:
            jobs = gh.paginated(f"/repos/{REPOSITORY}/actions/runs/{run_id}/attempts/{attempt}/jobs",
                                "jobs", deadline=poll_deadline)
            job = next((j for j in jobs if j["name"] == "Build (codemagic)"), None)
            if job and job["status"] == "completed":
                return
            status = cm.build(build_id, deadline=poll_deadline)["status"]
            if status in TERMINAL:
                raise RuntimeError(f"Codemagic ended while its GitHub job was unfinished ({status})")
            if (not job or job["status"] in {"queued", "waiting", "pending"}) and time.monotonic() >= queue_deadline:
                raise TimeoutError("Codemagic job did not start within five minutes of readiness")
            api_failure_since = None
        except (ApiError, TimeoutError) as exc:
            # Polling errors cannot extend the watchdog's wall-clock deadline.
            if isinstance(exc, TimeoutError) and str(exc).startswith("Codemagic job"):
                raise
            if api_failure_since is None:
                api_failure_since = poll_started
            if time.monotonic() - api_failure_since >= 120:
                raise RuntimeError("CI monitoring APIs were unavailable for two minutes") from exc
        time.sleep(min(5, max(0, deadline - time.monotonic())))
    raise TimeoutError("Codemagic watchdog reached its 20-minute deadline")


def watchdog():
    cm = Codemagic(os.environ["CODEMAGIC_API_TOKEN"])
    gh = GitHub(os.environ["GH_TOKEN"])
    build_id = os.environ["CM_BUILD_ID"]
    try:
        watch_jobs(cm, gh, build_id, os.environ["GITHUB_RUN_ID"], os.environ["GITHUB_RUN_ATTEMPT"])
    except (ApiError, TimeoutError, RuntimeError, KeyError, KeyboardInterrupt, InterruptedError):
        cancel_safely(cm, build_id)
        # A queued self-hosted job has no job execution timeout. Force-cancel
        # the run to bound queueing even if another always() job is present.
        try:
            gh.request("POST", f"/repos/{REPOSITORY}/actions/runs/{os.environ['GITHUB_RUN_ID']}/force-cancel")
        except ApiError as exc:
            if exc.status != 409:
                warning("GitHub cancellation could not be confirmed.")
        raise


def finalize():
    attempt = os.environ.get("PREPARE_ATTEMPT", "")
    if attempt and attempt != os.environ["GITHUB_RUN_ATTEMPT"]:
        raise RuntimeError("Partial reruns cannot reuse an ephemeral runner. Use Re-run all jobs or Run workflow.")
    cm_status = None
    if os.environ.get("CM_BUILD_ID") and os.environ.get("CODEMAGIC_API_TOKEN"):
        cm = Codemagic(os.environ["CODEMAGIC_API_TOKEN"])
        build_id = os.environ["CM_BUILD_ID"]
        deadline = time.monotonic() + 45
        try:
            while time.monotonic() < deadline:
                cm_status = cm.build(build_id, deadline=deadline)["status"]
                if cm_status in TERMINAL:
                    break
                time.sleep(3)
        except (ApiError, TimeoutError, RuntimeError):
            warning("Codemagic's final status could not be confirmed.")
        finally:
            if cm_status not in TERMINAL:
                cancel_safely(cm, build_id)
        summary(f"Codemagic final status: `{cm_status or 'unknown; cancellation requested'}`.")
    results = {key: os.environ.get(key, "skipped") for key in
               ("PREPARE_RESULT", "BUILD_RESULT", "WATCHDOG_RESULT")}
    summary("| Stage | Result |\n| --- | --- |\n" + "\n".join(
        f"| {key.removesuffix('_RESULT').lower()} | {value} |" for key, value in results.items()))
    if results["PREPARE_RESULT"] != "success" or results["BUILD_RESULT"] != "success":
        raise RuntimeError("The build did not complete successfully; see the job logs")
    if results["WATCHDOG_RESULT"] not in {"success", "skipped"}:
        raise RuntimeError("The Codemagic watchdog did not complete successfully")
    if os.environ.get("CM_READY") == "true" and cm_status != "finished":
        raise RuntimeError("The Codemagic runner did not finish and clean up successfully")


def interrupt(_signum, _frame):
    raise InterruptedError("CI operation canceled")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("prepare", "watchdog", "finalize"))
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, interrupt)
    try:
        globals()[args.command]()
    except (ApiError, RuntimeError, TimeoutError, InterruptedError, KeyError, ValueError) as exc:
        print("::error::" + str(exc).replace("\n", " "))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

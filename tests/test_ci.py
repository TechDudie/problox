"""Failure-path tests for paid-resource allocation and ephemeral-runner cleanup."""
from __future__ import annotations

import hashlib
import json
import os
import signal
import sys
import tarfile
import tempfile
import unittest
from contextlib import redirect_stdout
from io import BytesIO, StringIO
from pathlib import Path
from unittest.mock import Mock, patch
from urllib.error import HTTPError, URLError

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import ci_api
import codemagic
import gha_runner

BUILD_ID = "6ac81a5e7f134e8495310c40"


class Response(BytesIO):
    url = "https://release-assets.githubusercontent.com/runner"


class Clock:
    def __init__(self):
        self.now = 0

    def monotonic(self):
        return self.now

    def sleep(self, duration):
        self.now += duration


class ApiTests(unittest.TestCase):
    def test_non_json_error_reports_endpoint_without_response_body(self):
        response = Response(b"<html>secret token</html>")
        response.status = 200
        response.headers = {"Content-Type": "text/html; charset=utf-8"}
        with patch("ci_api.urlopen", return_value=response), self.assertRaisesRegex(RuntimeError, "HTTP 200, text/html") as error:
            ci_api.JsonApi("https://example.invalid", "Test").request("POST", "/builds")
        self.assertNotIn("secret token", str(error.exception))

    def test_reads_retry_but_build_creation_does_not(self):
        for method, retry, expected_calls in [("GET", True, 2), ("POST", False, 1)]:
            with self.subTest(method=method):
                error = HTTPError("https://example.invalid", 503, "busy", {}, BytesIO(b"secret body"))
                with patch("ci_api.urlopen", side_effect=[error, Response(b'{"ok":true}')]) as fetch, \
                        patch("ci_api.time.sleep"):
                    api = ci_api.JsonApi("https://example.invalid", "Test")
                    if retry:
                        self.assertTrue(api.request(method, "/", retry=retry)["ok"])
                    else:
                        with self.assertRaises(ci_api.ApiError) as failure:
                            api.request(method, "/", retry=retry)
                        self.assertNotIn("secret", str(failure.exception))
                    self.assertEqual(fetch.call_count, expected_calls)

    def test_rate_limit_never_sleeps_past_deadline(self):
        error = HTTPError("https://example.invalid", 429, "limited", {"ratelimit-reset": "3600"}, None)
        with patch("ci_api.urlopen", side_effect=error), patch("ci_api.time.monotonic", return_value=0), \
                patch("ci_api.time.sleep") as sleep:
            with self.assertRaises(TimeoutError):
                ci_api.JsonApi("https://example.invalid", "Test").request("GET", "/", retry=True, deadline=60)
            sleep.assert_not_called()

    def test_network_failure_does_not_retry_start(self):
        with patch("ci_api.urlopen", side_effect=URLError("connection reset")) as fetch:
            with self.assertRaises(ci_api.ApiError):
                ci_api.JsonApi("https://example.invalid", "Test").request("POST", "/")
            self.assertEqual(fetch.call_count, 1)

    def test_runner_pagination_reads_all_pages(self):
        gh = ci_api.GitHub("secret")
        gh.request = Mock(side_effect=[{"runners": [{"id": n} for n in range(100)]},
                                      {"runners": [{"id": 100}]}])
        self.assertEqual(len(gh.paginated("/runners", "runners")), 101)
        self.assertIn("page=2", gh.request.call_args.args[1])

    def test_cancellation_uses_documented_idempotent_endpoint(self):
        cm = ci_api.Codemagic("secret")
        cm.legacy.request = Mock()
        cm.cancel(BUILD_ID)
        self.assertEqual(cm.legacy.request.call_args.args, ("POST", f"/builds/{BUILD_ID}/cancel"))
        self.assertTrue(cm.legacy.request.call_args.kwargs["retry"])


class ControllerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        root = Path(self.temp.name)
        self.env = {"GITHUB_RUN_ID": "123", "GITHUB_RUN_ATTEMPT": "1",
                    "GITHUB_REPOSITORY": ci_api.REPOSITORY, "GITHUB_REF": "refs/heads/main",
                    "GITHUB_SHA": "a" * 40, "GITHUB_OUTPUT": str(root / "output"),
                    "GITHUB_STEP_SUMMARY": str(root / "summary"),
                    "CODEMAGIC_APP_ID": BUILD_ID, "CODEMAGIC_API_TOKEN": "cm-test-token",
                    "PROVISION_ATTEMPT": "1", "CM_BUILD_ID": BUILD_ID, "GH_TOKEN": "gh-test-token"}
        self.environment = patch.dict(os.environ, self.env)
        self.environment.start()
        self.addCleanup(self.environment.stop)

    def outputs(self):
        return dict(line.split("=", 1) for line in Path(self.env["GITHUB_OUTPUT"]).read_text().splitlines())

    def test_provision_allocates_once_and_returns_one_runner(self):
        cm = Mock()
        cm.request.return_value = {"data": {"id": BUILD_ID}}
        with patch("codemagic.Codemagic", return_value=cm), patch("codemagic.wait_ready"), redirect_stdout(StringIO()):
            codemagic.provision()
        cm.request.assert_called_once()
        payload = cm.request.call_args.args[2]
        self.assertEqual(payload["instance_type"], "mac_mini_m2")
        self.assertEqual(payload["environment"]["groups"], ["gha_runner"])
        self.assertEqual(payload["environment"]["variables"]["GHA_HEAD_SHA"], "a" * 40)
        self.assertNotIn("retry", cm.request.call_args.kwargs)
        outputs = self.outputs()
        self.assertEqual(outputs["build_id"], BUILD_ID)
        self.assertEqual(json.loads(outputs["runner"]),
                         ["self-hosted", "macOS", "ARM64", "codemagic", "problox-cm-123-1"])

    def test_missing_token_and_other_refs_never_allocate(self):
        for changes in [{"CODEMAGIC_API_TOKEN": ""}, {"GITHUB_REF": "refs/heads/feature"},
                        {"GITHUB_REF": "refs/tags/main"}]:
            with self.subTest(changes=changes), patch.dict(os.environ, changes), \
                    patch("codemagic.Codemagic") as cm:
                with self.assertRaises(RuntimeError):
                    codemagic.provision()
                cm.assert_not_called()

    def test_exhausted_quota_fails_without_starting_another_build(self):
        cm = Mock()
        cm.request.side_effect = ci_api.ApiError("Codemagic", 402)
        with patch("codemagic.Codemagic", return_value=cm), redirect_stdout(StringIO()), \
                self.assertRaisesRegex(RuntimeError, "Select github"):
            codemagic.provision()
        cm.request.assert_called_once()
        cm.cancel.assert_not_called()
        self.assertNotIn("runner", self.outputs())

    def test_startup_timeout_cancels_build_and_never_releases_runner(self):
        cm = Mock()
        cm.request.return_value = {"data": {"id": BUILD_ID}}
        with patch("codemagic.Codemagic", return_value=cm), \
                patch("codemagic.wait_ready", side_effect=TimeoutError("startup deadline")), \
                patch("codemagic.startup_diagnostics"), \
                redirect_stdout(StringIO()), self.assertRaisesRegex(RuntimeError, "startup deadline"):
            codemagic.provision()
        cm.cancel.assert_called_once_with(BUILD_ID)
        self.assertEqual(self.outputs()["build_id"], BUILD_ID)
        self.assertNotIn("runner", self.outputs())

    def test_cancellation_during_startup_cleans_up_and_propagates(self):
        cm = Mock()
        cm.request.return_value = {"data": {"id": BUILD_ID}}
        with patch("codemagic.Codemagic", return_value=cm), \
                patch("codemagic.wait_ready", side_effect=InterruptedError("canceled")), \
                redirect_stdout(StringIO()), \
                self.assertRaises(InterruptedError):
            codemagic.provision()
        cm.cancel.assert_called_once_with(BUILD_ID)

    def test_readiness_tolerates_initial_404_and_requires_bootstrap_success(self):
        clock = Clock()
        cm = Mock()
        cm.build.side_effect = [ci_api.ApiError("Codemagic", 404), {"status": "building"}, {"status": "building"}]
        cm.actions.side_effect = [[{"name": codemagic.BOOTSTRAP_ACTION, "status": None}],
                                  [{"name": codemagic.BOOTSTRAP_ACTION, "status": "success"}]]
        with patch("codemagic.time.monotonic", clock.monotonic), patch("codemagic.time.sleep", clock.sleep):
            codemagic.wait_ready(cm, BUILD_ID, 30)
        self.assertEqual(clock.now, 10)

    def test_failed_bootstrap_and_startup_deadline_are_bounded(self):
        for status in ["failed", "building"]:
            clock, cm = Clock(), Mock()
            cm.build.return_value = {"status": status}
            cm.actions.return_value = []
            with self.subTest(status=status), patch("codemagic.time.monotonic", clock.monotonic), \
                    patch("codemagic.time.sleep", clock.sleep):
                with self.assertRaises((RuntimeError, TimeoutError)):
                    codemagic.wait_ready(cm, BUILD_ID, 10)
                self.assertLessEqual(clock.now, 10)

    def test_fresh_attempt_has_distinct_runner_label(self):
        self.assertNotEqual(codemagic.runner_label("123", "1"), codemagic.runner_label("123", "2"))

    def test_partial_rerun_fails_before_touching_previous_build(self):
        with patch.dict(os.environ, {"PROVISION_ATTEMPT": "1", "GITHUB_RUN_ATTEMPT": "2"}), \
                patch("codemagic.Codemagic") as cm:
            with self.assertRaisesRegex(RuntimeError, "Re-run all jobs"):
                codemagic.monitor()
            cm.assert_not_called()

    def test_startup_diagnostics_only_forward_redacted_bootstrap_files(self):
        package = BytesIO()
        from zipfile import ZipFile
        with ZipFile(package, "w") as archive:
            archive.writestr("logs/bootstrap-error.log", "safe bootstrap error")
            archive.writestr("logs/other.log", "unrelated diagnostic")
        cm = Mock()
        cm.build.return_value = {"status": "failed", "artifacts": [{
            "name": "problox_artifacts.zip", "size_in_bytes": len(package.getvalue()),
            "short_lived_download_url": "https://example.invalid/archive?secret=signature"}]}
        with patch("codemagic.urlopen", return_value=Response(package.getvalue())), redirect_stdout(StringIO()) as logs:
            codemagic.startup_diagnostics(cm, BUILD_ID)
        self.assertIn("safe bootstrap error", logs.getvalue())
        self.assertNotIn("unrelated diagnostic", logs.getvalue())
        self.assertNotIn("signature", logs.getvalue())

    def test_queued_job_monitor_is_bounded(self):
        clock, cm, gh = Clock(), Mock(), Mock()
        cm.build.return_value = {"status": "building"}
        gh.paginated.return_value = [{"name": "Build (codemagic)", "status": "queued"}]
        with patch("codemagic.time.monotonic", clock.monotonic), patch("codemagic.time.sleep", clock.sleep), \
                self.assertRaisesRegex(TimeoutError, "five minutes"):
            codemagic.watch_jobs(cm, gh, BUILD_ID, "123", "1")
        self.assertEqual(clock.now, codemagic.QUEUE_SECONDS)

    def test_monitor_failure_cancels_both_services(self):
        cm, gh = Mock(), Mock()
        with patch.dict(os.environ, {"CM_BUILD_ID": BUILD_ID, "GH_TOKEN": "gh-test-token"}), \
                patch("codemagic.Codemagic", return_value=cm), patch("codemagic.GitHub", return_value=gh), \
                patch("codemagic.watch_jobs", side_effect=RuntimeError("listener lost")), \
                self.assertRaisesRegex(RuntimeError, "listener lost"):
            codemagic.monitor()
        cm.cancel.assert_called_once_with(BUILD_ID)
        gh.request.assert_called_once_with("POST", f"/repos/{ci_api.REPOSITORY}/actions/runs/123/force-cancel")

    def test_completed_failed_job_does_not_wait_for_a_nonexistent_next_job(self):
        cm, gh = Mock(), Mock()
        gh.paginated.return_value = [{"name": "Build (codemagic)", "status": "completed", "conclusion": "failure"}]
        codemagic.watch_jobs(cm, gh, BUILD_ID, "123", "1")
        cm.build.assert_not_called()

    def test_monitor_requires_successful_cleanup_after_job_completion(self):
        for status in ["finished", "failed"]:
            cm, gh = Mock(), Mock()
            cm.build.return_value = {"status": status}
            with self.subTest(status=status), patch("codemagic.Codemagic", return_value=cm), \
                    patch("codemagic.GitHub", return_value=gh), patch("codemagic.watch_jobs"), \
                    redirect_stdout(StringIO()):
                if status == "finished":
                    codemagic.monitor()
                else:
                    with self.assertRaisesRegex(RuntimeError, "clean up successfully"):
                        codemagic.monitor()
                cm.cancel.assert_not_called()
                gh.request.assert_not_called()

    def test_cleanup_deadline_cancels_codemagic_without_cancelling_completed_github_job(self):
        clock, cm, gh = Clock(), Mock(), Mock()
        cm.build.return_value = {"status": "building"}
        with patch("codemagic.Codemagic", return_value=cm), patch("codemagic.GitHub", return_value=gh), \
                patch("codemagic.watch_jobs"), patch("codemagic.time.monotonic", clock.monotonic), \
                patch("codemagic.time.sleep", clock.sleep), self.assertRaisesRegex(TimeoutError, "cleanup"):
            codemagic.monitor()
        self.assertEqual(clock.now, 45)
        cm.cancel.assert_called_once_with(BUILD_ID)
        gh.request.assert_not_called()

    def test_interrupt_during_monitor_cancels_both_services(self):
        cm, gh = Mock(), Mock()
        with patch("codemagic.Codemagic", return_value=cm), patch("codemagic.GitHub", return_value=gh), \
                patch("codemagic.watch_jobs", side_effect=InterruptedError("canceled")), \
                self.assertRaises(InterruptedError):
            codemagic.monitor()
        cm.cancel.assert_called_once_with(BUILD_ID)
        gh.request.assert_called_once_with("POST", f"/repos/{ci_api.REPOSITORY}/actions/runs/123/force-cancel")


class RunnerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name) / ".gha-runner"
        self.directory.mkdir()
        (self.directory / "logs").mkdir()

    def test_dotnet_runner_settings_with_utf8_bom_are_readable(self):
        settings = self.directory / ".runner"
        settings.write_bytes(b'\xef\xbb\xbf{"agentId":1234,"agentName":"problox-cm-123-1"}')
        self.assertEqual(gha_runner.runner_id_from_settings(settings), 1234)

    def test_listener_environment_excludes_service_credentials(self):
        with patch.dict(os.environ, {"GHA_RUNNER_PAT": "pat", "CODEMAGIC_API_TOKEN": "cm",
                                     "GH_TOKEN": "gh", "CM_SECRET": "other"}):
            environment = gha_runner.clean_environment()
        self.assertTrue(set(environment).issubset(gha_runner.ENVIRONMENT_KEYS))
        self.assertFalse({"GHA_RUNNER_PAT", "CODEMAGIC_API_TOKEN", "GH_TOKEN", "CM_SECRET"} & environment.keys())

    def test_cleanup_deletes_only_registered_runner_and_preserves_redacted_logs(self):
        runner = self.directory / "runner"
        (runner / "_diag").mkdir(parents=True)
        (runner / ".credentials").write_text("runtime credentials")
        (runner / "_diag" / "Runner.log").write_text("secret-pat Bearer runtime-token ghp_abcdef")
        gha_runner.atomic_json(self.directory / "state.json", {"name": "problox-cm-123-1", "runner_id": 1234})
        gh = Mock()
        gh.request.side_effect = ci_api.ApiError("GitHub", 404)  # auto-deregistered
        with patch.dict(os.environ, {"GHA_RUNNER_PAT": "secret-pat"}), patch("gha_runner.GitHub", return_value=gh):
            gha_runner.cleanup(self.directory)
            gha_runner.cleanup(self.directory)  # idempotent
        gh.request.assert_called_once_with("DELETE", f"/repos/{ci_api.REPOSITORY}/actions/runners/1234", retry=True)
        self.assertFalse(runner.exists())
        log = (self.directory / "logs" / "Runner.log").read_text()
        for secret in ["secret-pat", "runtime-token", "ghp_abcdef"]:
            self.assertNotIn(secret, log)

    def test_cleanup_recovers_detached_listener_pid(self):
        gha_runner.atomic_json(self.directory / "state.json", {"name": "problox-cm-123-1", "worker_pid": 123})
        gha_runner.atomic_json(self.directory / "listener.json", {"pid": 456})
        gh = Mock()
        gh.paginated.return_value = []
        with patch.dict(os.environ, {"GHA_RUNNER_PAT": "pat"}), patch("gha_runner.GitHub", return_value=gh), \
                patch("gha_runner.stop_group") as stop:
            gha_runner.cleanup(self.directory)
        self.assertEqual([call.args[0] for call in stop.call_args_list], [123, 456])

    def test_invalid_checksum_is_rejected_before_extraction(self):
        gh = Mock()
        gh.request.return_value = {"tag_name": "v2.338.0", "assets": [{
            "name": "actions-runner-osx-arm64-2.338.0.tar.gz", "digest": "sha256:" + "0" * 64}]}
        with patch("gha_runner.GitHub", return_value=gh), patch("gha_runner.urlopen", return_value=Response(b"corrupt")), \
                self.assertRaisesRegex(RuntimeError, "SHA-256 verification"):
            gha_runner.download_runner(self.directory)
        self.assertFalse((self.directory / "runner").exists())

    def test_verified_archive_rejects_path_traversal(self):
        package = BytesIO()
        with tarfile.open(fileobj=package, mode="w:gz") as archive:
            info = tarfile.TarInfo("../../outside")
            info.size = 1
            archive.addfile(info, BytesIO(b"x"))
        data = package.getvalue()
        gh = Mock()
        gh.request.return_value = {"tag_name": "v2.338.0", "assets": [{
            "name": "actions-runner-osx-arm64-2.338.0.tar.gz", "digest": "sha256:" + hashlib.sha256(data).hexdigest()}]}
        with patch("gha_runner.GitHub", return_value=gh), patch("gha_runner.urlopen", return_value=Response(data)), \
                self.assertRaises(tarfile.FilterError):
            gha_runner.download_runner(self.directory)
        self.assertFalse((Path(self.temp.name) / "outside").exists())

    @unittest.skipUnless(os.name == "posix", "actual runner process groups require POSIX")
    def test_worker_stops_an_idle_listener_without_inheriting_pat(self):
        runner = self.directory / "runner"
        runner.mkdir()
        script = runner / "run.sh"
        script.write_text('#!/bin/sh\n[ -z "$GHA_RUNNER_PAT" ] || exit 99\nsleep 30\n')
        script.chmod(0o755)
        previous_term, previous_int = signal.getsignal(signal.SIGTERM), signal.getsignal(signal.SIGINT)
        try:
            with patch.dict(os.environ, {"GHA_RUNNER_PAT": "pat"}), patch("gha_runner.IDLE_SECONDS", 0):
                self.assertEqual(gha_runner.worker(self.directory), 124)
        finally:
            signal.signal(signal.SIGTERM, previous_term)
            signal.signal(signal.SIGINT, previous_int)
        result = json.loads((self.directory / "result.json").read_text())
        self.assertEqual(result["reason"], "Runner idle timeout")


if __name__ == "__main__":
    unittest.main()

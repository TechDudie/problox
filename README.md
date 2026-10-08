# Problox

Use this directory as the GitHub repository root. GitHub discovers workflows
in the repository's [.github/workflows](https://docs.github.com/en/actions/reference/workflows-and-actions/workflow-syntax)
directory.

Run **Actions → Build Problox → Run workflow**. On `main`, the workflow starts
a temporary Codemagic M2 runner, waits for it to connect, and builds in parallel
on that runner and the existing
[GitHub-hosted ARM64 macOS 15 runner](https://docs.github.com/en/actions/reference/runners/github-hosted-runners).
Both builds use the same repository commit and Roblox player release. Download
`Problox-arm64-github-attempt-<n>` or `Problox-arm64-codemagic-attempt-<n>`;
each contains `Problox-arm64.dmg`. Artifacts expire after one day.

If Codemagic is unavailable, has exhausted its free minutes, or does not become
ready within ten minutes, the workflow builds on GitHub and reports a warning
in its run summary. Builds dispatched from other branches or tags use GitHub
only. A build failure after the Codemagic runner has started still fails the
workflow; either runner's completed artifact remains available.

Each run downloads the latest official Roblox ARM64 player from Roblox's CDN,
verifies its original signature, embeds the SOCKS5 TCP/UDP and WebKit proxy patch,
renames it `Problox.app`, and sets both the bundle and signing identifier to
`org.smsd.roblox`. Original executable entitlements are preserved. Signing is
ad hoc; it requires no certificate secrets and does not notarize the app.
The DMG includes an Applications shortcut.

Requires macOS 14 or newer. At runtime, the app reads the user's `~/.proxy`:

```text
proxy.example.com:1080
```

The endpoint must be an unauthenticated SOCKS5 server supporting UDP ASSOCIATE.
No proxy address or login data is included in the build. Roblox's native updates
can replace the patch; rerun the workflow to package a new patched release.

To build locally on macOS with Xcode Command Line Tools, jq and uv:

```sh
bash build.sh
```

To use a specific upstream release locally, set
`ROBLOX_RELEASE=version-<16 lowercase hexadecimal digits>` when invoking the
script. The CI workflow resolves this value once for both runners.

## Codemagic setup

The Codemagic application must be connected to this repository and use its
individual free plan with paid overages disabled. The plan includes 500 M2
macOS minutes per month and one simultaneous Codemagic build. Other Codemagic
applications share that allowance. GitHub compute and artifact storage remain
subject to the GitHub account's existing quotas.

1. In Codemagic's app variables, keep the encrypted `GHA_RUNNER_PAT` secret in
   group `gha_runner`. A fine-grained GitHub PAT needs access to this repository
   with **Administration: write** for runner registration and removal. A
   classic PAT for this private repository needs `repo` scope. This PAT stays
   in Codemagic.
2. Set GitHub Actions variable `CODEMAGIC_APP_ID` to
   `6ac81a5e7f134e8495310c40`.
3. Store the separate Codemagic API token as a GitHub Actions secret:

   ```sh
   gh secret set CODEMAGIC_API_TOKEN --repo TechDudie/problox
   ```

   Enter it at the CLI prompt. The workflow uses it to start, monitor, and
   cancel the Codemagic build. Never commit a token to YAML or paste it into
   logs.
4. Commit the root `codemagic.yaml` and the workflow/helpers together to `main`,
   then launch **Build Problox**. If the dashboard needs a configuration scan,
   select `main` and check for `codemagic.yaml`; its workflow ID is `gha-runner`.

The existing webhooks require no changes. This Codemagic workflow has no push
or pull-request triggers: GitHub starts it through the API, preventing an
extra runner without a matching job.

Use **Re-run all jobs** or a fresh **Run workflow** for retries. A partial
rerun is rejected before queueing a job on an already-removed runner. Each
attempt receives a unique runner label and artifact names. Workflow runs are
serialized to respect Codemagic's one-build concurrency; the two builds within
a run execute together.

The runner handles one job and then deregisters. Its listener receives a
minimal environment without Codemagic secrets. Cleanup deletes its local
credentials and workspace, and redacted diagnostics are retained on the
Codemagic build page. An unused listener stops after five minutes; GitHub build
jobs time out after fifteen minutes; Codemagic has a twenty-five-minute hard
limit. A watchdog cancels a stranded GitHub workflow instead of leaving a
self-hosted job queued indefinitely. Abrupt VM loss can prevent immediate
cleanup; GitHub removes disconnected ephemeral runners after one day.

Repository writers and changes to `main` must be trusted. The main-branch
condition controls normal execution; a writer who can change workflows can
also change that condition. Build jobs have read-only repository permissions,
while only the queue watchdog can cancel GitHub runs.

Rotate the GitHub PAT in Codemagic's encrypted variable group and rotate the
Codemagic API token in the GitHub secret. The official runner is downloaded
with SHA-256 verification and automatic updates enabled. Dependabot checks
the commit-pinned Actions dependencies weekly.

Run orchestration checks with `python3 -m unittest discover -s tests -v`.
The POSIX process-group test also runs in the workflow's Linux preparation job.

`proxy/` and the Mach-O patching routines in `patch.py` are copied from the
existing Roblox proxy implementation. This directory has no dependency on its
parent workspace.

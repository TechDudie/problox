# Problox

Use this directory as the GitHub repository root. GitHub discovers workflows
in the repository's [.github/workflows](https://docs.github.com/en/actions/reference/workflows-and-actions/workflow-syntax)
directory.

Run **Actions → Build Problox → Run workflow** and choose **Build runner**:

- `codemagic` (default): start a temporary Codemagic M2 self-hosted runner and
  build on it. This option requires the `main` branch.
- `github`: build directly on the
  [GitHub-hosted ARM64 macOS 15 runner](https://docs.github.com/en/actions/reference/runners/github-hosted-runners),
  without starting Codemagic or its provisioning and monitoring jobs.

Each run builds once at the selected commit and uploads one `Problox-arm64`
artifact. Download and unzip it to get `Problox-arm64.dmg`. Artifacts expire
after one day; rerunning a successful build replaces that run's artifact.

If Codemagic is unavailable, has exhausted its free minutes, or does not become
ready within ten minutes, the run fails with a clear error. Select `github` in
a new manual launch to build on GitHub. Use `github` for other branches or tags.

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
script. CI resolves the latest release inside its single build job.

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

For Codemagic retries, use **Re-run all jobs** or a fresh **Run workflow** so
provisioning creates a new runner. A partial rerun cannot queue a build on an
already-removed runner. Each attempt receives a unique runner label. Runs are
serialized per provider to respect Codemagic's one-build concurrency without
making GitHub builds wait for Codemagic runs.

The runner handles one job and then deregisters. Its listener receives a
minimal environment without Codemagic secrets. Cleanup deletes its local
credentials and workspace, and redacted diagnostics are retained on the
Codemagic build page. An unused listener stops after five minutes; GitHub build
jobs time out after fifteen minutes; Codemagic has a twenty-five-minute hard
limit. The monitor also confirms cleanup and cancels a stranded GitHub workflow
instead of leaving a self-hosted job queued indefinitely. Abrupt VM loss can
prevent immediate cleanup; GitHub removes disconnected ephemeral runners after
one day.

Repository writers and changes to `main` must be trusted. The main-branch
condition controls normal execution; a writer who can change workflows can
also change that condition. Build jobs have read-only repository permissions,
while only the Codemagic monitor can cancel GitHub runs.

Rotate the GitHub PAT in Codemagic's encrypted variable group and rotate the
Codemagic API token in the GitHub secret. The official runner is downloaded
with SHA-256 verification and automatic updates enabled. Dependabot checks
the commit-pinned Actions dependencies weekly.

Run orchestration checks with `python3 -m unittest discover -s tests -v`.
These checks run during development; the build workflow does not rerun them
on every manual launch.

`proxy/` and the Mach-O patching routines in `patch.py` are copied from the
existing Roblox proxy implementation. This directory has no dependency on its
parent workspace.

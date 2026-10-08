# Problox

Use this directory as the GitHub repository root. GitHub discovers workflows
in the repository's [.github/workflows](https://docs.github.com/en/actions/reference/workflows-and-actions/workflow-syntax)
directory.

Run **Actions → Build Problox → Run workflow** and download the `Problox-arm64`
artifact containing `Problox-arm64.dmg`.

The single job uses an
[ARM64 macOS 15 runner](https://docs.github.com/en/actions/reference/runners/github-hosted-runners).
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

`proxy/` and the Mach-O patching routines in `patch.py` are copied from the
existing Roblox proxy implementation. This directory has no dependency on its
parent workspace.

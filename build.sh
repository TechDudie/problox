#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"

work_dir=$(mktemp -d)
trap 'rm -rf "$work_dir"' EXIT
mkdir -p build "$work_dir/dmg"
curl_args=(--fail --silent --show-error --location --retry 3 --connect-timeout 15
  --max-time 300 --proto '=https' --proto-redir '=https')
release=${ROBLOX_RELEASE:-}
if [[ -z "$release" ]]; then
  release=$(curl "${curl_args[@]}" https://clientsettingscdn.roblox.com/v2/client-version/MacPlayer |
    jq -er '.clientVersionUpload | select(test("^version-[a-f0-9]{16}$"))')
fi
if [[ ! "$release" =~ ^version-[a-f0-9]{16}$ ]]; then
  printf 'Invalid ROBLOX_RELEASE\n' >&2
  exit 1
fi
printf 'Building Roblox release %s\n' "$release"
curl "${curl_args[@]}" -o "$work_dir/Roblox.zip" \
  "https://setup.rbxcdn.com/mac/arm64/${release}-RobloxPlayer.zip"
ditto -x -k "$work_dir/Roblox.zip" "$work_dir/upstream"
mv "$work_dir/upstream/RobloxPlayer.app" "$work_dir/dmg/Problox.app"

# The ARM64 player includes a universal installer helper.
clang++ -arch arm64 -arch x86_64 -mmacosx-version-min=14.0 -std=c++17 -O2 \
  -Wall -Wextra -fobjc-arc -dynamiclib \
  proxy/shim.cpp proxy/transport.cpp proxy/webview.mm \
  -framework WebKit -framework Network \
  -install_name @loader_path/roblox-proxy.dylib -o "$work_dir/roblox-proxy.dylib"
codesign --force --sign - --timestamp=none "$work_dir/roblox-proxy.dylib"
uv run --no-project patch.py "$work_dir/dmg/Problox.app" "$work_dir/roblox-proxy.dylib"

ln -s /Applications "$work_dir/dmg/Applications"
hdiutil create -volname Problox -srcfolder "$work_dir/dmg" -format UDZO -ov \
  build/Problox-arm64.dmg
hdiutil verify build/Problox-arm64.dmg

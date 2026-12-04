#!/bin/bash
# Start GoldenEye in VR (OpenXR via WiVRn). WiVRn runs this when the headset
# connects, or from its "start application" button in the headset.
cd "$(dirname "$(readlink -f "$0")")"
# Programs started from the WiVRn Flatpak run on the host without its
# environment, so point the OpenXR loader at WiVRn's runtime explicitly.
export XR_RUNTIME_JSON="${XR_RUNTIME_JSON:-$HOME/.local/share/flatpak/app/io.github.wivrn.wivrn/current/active/files/share/openxr/1/openxr_wivrn.json}"
# Use the most recently built GoldenEye under out/build/ (any preset folder).
BIN=$(ls -t out/build/*/GoldenEye 2>/dev/null | head -n 1)
[ -n "$BIN" ] || { echo "GoldenEye build not found under out/build/" >&2; exit 1; }
exec "$BIN" --game_data_root=assets --fullscreen=false \
  --window_width=1280 --window_height=720 \
  --ge_vr_enable=true --resolution_scale=2 --ge_vr_fov=95 "$@"

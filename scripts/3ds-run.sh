#!/usr/bin/env bash
# Builds the 3DS probe, sends it to the console over WiFi with 3dslink and prints its output.
# On the 3DS, open the Homebrew Launcher and press Y first.
#
#   ./scripts/3ds-run.sh              find the console on the network
#   ./scripts/3ds-run.sh 192.168.1.50 use this address
#
# The output is also written to build-3ds/3dslink.log. The script returns when the probe exits.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
if [ -z "${DEVKITPRO:-}" ] && [ -f /etc/profile.d/devkit-env.sh ]; then
  source /etc/profile.d/devkit-env.sh
fi
LINK="${DEVKITPRO:-/opt/devkitpro}/tools/bin/3dslink"
BUILD="$ROOT/build-3ds"
APP="$BUILD/platforms/3ds/redbound_3ds.3dsx"

cmake --build "$BUILD"
ARGS=(-s)
if [ $# -ge 1 ]; then ARGS+=(-a "$1"); fi
"$LINK" "${ARGS[@]}" "$APP" 2>&1 | tee "$BUILD/3dslink.log"

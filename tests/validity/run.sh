#!/bin/bash
# Run on macOS with the same GLib prefix as ridgekeyd. No sensor or root required.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
daemon="$here/../../src/daemon"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# Compile against a private scratch directory. Never read the installed identity.
cc -std=gnu11 -Wall -Wextra -I"$daemon" "-DRK_VALIDITY_PARENT=\"$work\"" \
  "$here/config.c" "$daemon/validity-config.c" \
  $(pkg-config --cflags --libs gio-2.0) -o "$work/test-config"
"$work/test-config"

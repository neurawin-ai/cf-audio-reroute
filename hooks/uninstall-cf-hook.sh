#!/usr/bin/env bash
# Cleanly restore the original Cuttlefish `crosvm` binary backed up by install-cf-hook.sh.
#
# Usage (on the Cuttlefish Linux host):
#   ./hooks/uninstall-cf-hook.sh [/home/neura/cf-fenrir]
set -euo pipefail

CF_HOME="${1:-/home/neura/cf-fenrir}"
REAL_BIN="$(find "$CF_HOME" -maxdepth 4 -type f -name 'crosvm.real' | head -n 1 || true)"

if [ -z "$REAL_BIN" ]; then
  echo "No crosvm.real backup found under ${CF_HOME} — nothing to restore."
  exit 0
fi

CROSVM_BIN="${REAL_BIN%.real}"
mv -f "$REAL_BIN" "$CROSVM_BIN"
echo "Restored original crosvm -> ${CROSVM_BIN}"

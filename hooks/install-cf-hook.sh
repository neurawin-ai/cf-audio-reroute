#!/usr/bin/env bash
# Reversible zero-rebuild Phase-1 hook for Cuttlefish on Linux (e.g. Raspberry Pi 5).
#
# Wraps Cuttlefish's `crosvm` binary so that whenever `cf-audio-reroute` is listening
# on $CF_AUDIO_REROUTE_SOCK (default: /tmp/cf-audio-reroute.sock), crosvm's
# `--sound=<audio_server.sock>` flag is transparently redirected to cf-audio-reroute.
#
# Because Cuttlefish's `webRTC` binary simply stays idle in accept() on its unused
# audio_server_fd (0% audio CPU, zero Opus encoding), `webRTC` needs NO modification.
# If cf-audio-reroute is NOT running, crosvm transparently falls back to stock WebRTC audio.
#
# Usage (on the Cuttlefish Linux host):
#   ./hooks/install-cf-hook.sh [/home/neura/cf-fenrir]
set -euo pipefail

CF_HOME="${1:-/home/neura/cf-fenrir}"

# Locate crosvm inside the Cuttlefish host package (supports aarch64 and x86_64 layouts)
CROSVM_BIN="$(find "$CF_HOME" -maxdepth 4 -type f -name crosvm ! -name '*.real' | head -n 1 || true)"
if [ -z "$CROSVM_BIN" ]; then
  echo "ERROR: Could not find crosvm binary under ${CF_HOME}" >&2
  exit 1
fi

REAL_BIN="${CROSVM_BIN}.real"
if [ -f "$REAL_BIN" ]; then
  echo "Hook already installed at ${CROSVM_BIN} (backup: ${REAL_BIN}). Updating wrapper..."
else
  mv "$CROSVM_BIN" "$REAL_BIN"
  echo "Backed up original crosvm -> ${REAL_BIN}"
fi

cat > "$CROSVM_BIN" <<'EOF'
#!/usr/bin/env bash
REAL_BIN="${0}.real"
REROUTE_SOCK="${CF_AUDIO_REROUTE_SOCK:-/tmp/cf-audio-reroute.sock}"

if [ -S "$REROUTE_SOCK" ]; then
  ARGS=()
  for arg in "$@"; do
    case "$arg" in
      --sound=*)
        ARGS+=("--sound=${REROUTE_SOCK}")
        ;;
      *)
        ARGS+=("$arg")
        ;;
    esac
  done
  exec "$REAL_BIN" "${ARGS[@]}"
fi

exec "$REAL_BIN" "$@"
EOF

chmod +x "$CROSVM_BIN"
bash -n "$CROSVM_BIN"
echo "Installed cf-audio-reroute hook at ${CROSVM_BIN}"
echo "When ${CF_AUDIO_REROUTE_SOCK:-/tmp/cf-audio-reroute.sock} exists, crosvm audio routes directly to cf-audio-reroute."

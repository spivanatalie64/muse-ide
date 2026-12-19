#!/usr/bin/env bash
# Installs the native Muse IDE servers into /opt/muse-ide/ide/ (needs root).
# Does NOT touch server.py / terminal-server.py -- leaving the old files in
# place until the Electron main.js spawn lines are switched over.
set -euo pipefail
cd "$(dirname "$0")"

DEST=${DEST:-/opt/muse-ide/ide}
if [ "$(id -u)" -ne 0 ] && [ ! -w "$DEST" ]; then
  echo "install.sh: $DEST is not writable -- run with sudo." >&2
  exit 1
fi
if [ ! -x c/muse-server ] || [ ! -x terminal/target/release/muse-terminal ]; then
  echo "install.sh: build first (make)" >&2
  exit 1
fi

install -Dm755 c/muse-server "$DEST/muse-server"
install -Dm755 terminal/target/release/muse-terminal "$DEST/muse-terminal"

echo "installed:"
ls -l "$DEST/muse-server" "$DEST/muse-terminal"
cat <<'EOF'

Next step (not done by this script): Electron main.js still spawns
`python3 server.py` and `python3 terminal-server.py` inside app.asar.
Point it at /opt/muse-ide/ide/muse-server and /opt/muse-ide/ide/muse-terminal
and drop the `python3` argv entry.
EOF

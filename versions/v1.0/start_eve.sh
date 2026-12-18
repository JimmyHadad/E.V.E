#!/usr/bin/env bash
set -e
DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$DIR"
if [[ ! -x "$DIR/.venv/bin/python3" ]]; then
  echo "Create the virtual environment and install requirements first (see README.md)." >&2
  exit 1
fi
(sleep 2 && xdg-open "http://127.0.0.1:8000" >/dev/null 2>&1 || true) &
exec "$DIR/.venv/bin/python3" "$DIR/eve_brain_backend/server_r3.py"

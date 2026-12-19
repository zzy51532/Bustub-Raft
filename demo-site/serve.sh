#!/usr/bin/env bash
# Local demo-site server with a small runner API for the seven demo scripts.
# Static-only fallback: python3 -m http.server 8080 (run buttons disabled).
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT="${1:-8080}"
echo "open: http://127.0.0.1:${PORT}/demo-site/"
exec python3 "${SCRIPT_DIR}/serve.py" "${PORT}"

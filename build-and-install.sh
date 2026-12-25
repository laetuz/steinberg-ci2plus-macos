#!/bin/zsh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

if ! command -v clang >/dev/null 2>&1; then
  echo "Error: clang not found. Install Xcode Command Line Tools first:"
  echo "  xcode-select --install"
  exit 1
fi

echo "Building Universal (arm64 + x86_64) Steinberg CI2+ driver and daemon..."
make clean
make

exec "$SCRIPT_DIR/install.sh"

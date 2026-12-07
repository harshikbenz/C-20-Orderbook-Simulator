#!/usr/bin/env bash
# Creates .venv with the pinned build tools (cmake, ninja, clang-format, clang-tidy).
# Needs only python3; no Homebrew or system package manager.
set -euo pipefail
cd "$(dirname "$0")/.."
python3 -m venv .venv
.venv/bin/python -m pip install --quiet --upgrade pip
.venv/bin/python -m pip install --quiet -r requirements-dev.txt
echo "Build tools installed. Activate them with:  source .venv/bin/activate"

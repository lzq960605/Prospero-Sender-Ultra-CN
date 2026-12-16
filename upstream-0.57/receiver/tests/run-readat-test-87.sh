#!/usr/bin/env bash
# Receiver 87's file read-back over a lane, checked on this PC (WSL Ubuntu, as root):
#   cd ~/ps5-build && sudo bash receiver-app-0.14/tests/run-readat-test-87.sh
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
python3 "$here/test_readat_87.py"

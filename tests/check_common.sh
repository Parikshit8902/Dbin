#!/usr/bin/env bash
# Checks that the shared "DBIN COMMON" block is identical in the three programs.
set -euo pipefail
cd "$(dirname "$0")/.."

extract() {
  sed -n '/===== BEGIN DBIN COMMON =====/,/===== END DBIN COMMON =====/p' "$1"
}

reference=Super_User/SU.c
if [ -z "$(extract "$reference")" ]; then
  echo "FAIL: no DBIN COMMON block found in $reference"
  exit 1
fi

status=0
for file in Normal_User/NU.c Central_Repository/CR.c; do
  if diff <(extract "$reference") <(extract "$file") > /dev/null; then
    echo "ok: $file matches $reference"
  else
    echo "FAIL: the DBIN COMMON block in $file differs from $reference:"
    diff <(extract "$reference") <(extract "$file") | head -40
    status=1
  fi
done
exit $status

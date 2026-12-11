#!/usr/bin/env bash
# Push this repo to a balena fleet with the compose file that suits the fleet's
# device type. balena picks Dockerfiles per device type, but not compose files, so:
#
#   raspberry-pi (Pi Zero / Pi 1, one core)  -> docker-compose.pi-zero.yml (lean, direct mode)
#   anything else (Pi 3, Pi 4, ...)          -> docker-compose.yml (full stack)
#
# The working tree (tracked plus untracked, minus .gitignore'd files) is copied to a
# temporary directory with the chosen file as docker-compose.yml, and pushed from there.
#
# Usage: scripts/deploy.sh <fleet> [balena push options, e.g. --draft --note "..."]
#        COMPOSE=docker-compose.yml scripts/deploy.sh <fleet>   # force a compose file
set -euo pipefail

FLEET=${1:?usage: scripts/deploy.sh <fleet> [balena push options]}
shift

cd "$(git rev-parse --show-toplevel)"

# An expired balena CLI refuses to run without --unsupported; a current one rejects it.
BALENA=(balena)
balena version >/dev/null 2>&1 || BALENA=(balena --unsupported)

if [[ -z "${COMPOSE:-}" ]]; then
  DEVICE_TYPE=$("${BALENA[@]}" fleet "$FLEET" --json | python3 -c '
import json, sys
f = json.load(sys.stdin)
dt = f.get("device_type") or (f.get("is_for__device_type") or [{}])[0].get("slug")
print(dt or "")')
  [[ -n "$DEVICE_TYPE" ]] || { echo "Could not read the device type of fleet $FLEET" >&2; exit 1; }
  case "$DEVICE_TYPE" in
    raspberry-pi) COMPOSE=docker-compose.pi-zero.yml ;;
    *)            COMPOSE=docker-compose.yml ;;
  esac
  echo "Fleet $FLEET is $DEVICE_TYPE: using $COMPOSE"
fi
[[ -f "$COMPOSE" ]] || { echo "No such compose file: $COMPOSE" >&2; exit 1; }

[[ -z "$(git status --porcelain)" ]] || echo "Note: pushing uncommitted changes from the working tree"

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
git ls-files -z --cached --others --exclude-standard |
  while IFS= read -r -d '' f; do [[ -e "$f" ]] && printf '%s\0' "$f"; done |
  tar --null -T - -cf - | tar -xf - -C "$STAGE"
cp "$COMPOSE" "$STAGE/docker-compose.yml"

cd "$STAGE"
"${BALENA[@]}" push "$FLEET" "$@"

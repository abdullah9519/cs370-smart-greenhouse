#!/bin/sh
# b5_docker.sh - run the B5 evaluation in the Linux reference image (gcc:14).
# Owner: Abdullah. Usage, from the host: sh scripts/eval/b5_docker.sh
# Installs Debian's python3-matplotlib in the throwaway container (dev
# tooling for the plots; the product itself never uses Python or the network).
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
REV=$(git -C "$REPO" rev-parse HEAD)
if [ -z "$(git -C "$REPO" status --porcelain -- scripts/eval src include)" ]; then DIRTY=0; else DIRTY=1; fi
docker run --rm -v "$REPO":/w -w /w -e GIT_REV="$REV" -e GIT_DIRTY="$DIRTY" gcc:14 sh -c '
    set -e
    apt-get -qq update >/dev/null
    DEBIAN_FRONTEND=noninteractive apt-get -qq install -y python3-matplotlib >/dev/null
    sh scripts/eval/b5_run.sh'

#!/bin/sh
# Runs a command in the development container, building the image if needed.
#   scripts/dev.sh cmake --build build
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
docker image inspect heapwhy-dev >/dev/null 2>&1 || docker build -t heapwhy-dev "$root/docker"
tty=""; [ -t 0 ] && [ -t 1 ] && tty="-it"
# Core dumps need the ulimit, gcore needs ptrace.
exec docker run --rm $tty --init --ulimit core=-1 --cap-add=SYS_PTRACE \
  -v "$root:/src" -v heapwhy-build:/build -v heapwhy-ccache:/root/.cache/ccache \
  -w /src heapwhy-dev "$@"

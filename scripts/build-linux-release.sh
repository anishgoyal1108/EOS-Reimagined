#!/usr/bin/env bash
# Ubuntu 22.04, because files built on a newer Linux do not start on an older one.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
[ $# -ge 1 ] || { echo "usage: $0 BUILD_DIR [CMAKE_OPTION...]" >&2; exit 2; }
mkdir -p "$1"
build="$(cd "$1" && pwd)"
shift

user=(--user "$(id -u):$(id -g)")
if command -v podman >/dev/null 2>&1; then
    engine=podman
    user+=(--userns=keep-id)
else
    engine=docker
fi

"$engine" build -t eosr-linux-release - <<'EOF'
FROM docker.io/library/ubuntu:22.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    cmake g++ make python3 xauth xvfb libfontconfig1-dev libx11-dev libxcursor-dev libxext-dev \
    libxfixes-dev libxft-dev libxinerama-dev libxrender-dev && rm -rf /var/lib/apt/lists/*
EOF

"$engine" run --rm --init "${user[@]}" --security-opt label=disable \
    -e HOME=/tmp -e JOBS="${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}" \
    -v "$root:/src:ro" -v "$build:/build" eosr-linux-release bash -euc '
        cmake -S /src -B /build -DCMAKE_BUILD_TYPE=Release -DBUILD_MANAGER=ON "$@"
        cmake --build /build --parallel "$JOBS"
        ctest --test-dir /build --output-on-failure
        cd /build
        python3 -B /src/tools/check_binaries.py \
            libEOSSDK-Linux-Shipping.so eosr-companion eos-reimagined-companion \
            eos-reimagined-manager eosr-manager-cli
    ' build "$@"

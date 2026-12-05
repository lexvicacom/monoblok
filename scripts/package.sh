#!/usr/bin/env bash
# Build monoblok and bundle it into a release tarball under dist/.
#
# Usage: scripts/package.sh VERSION PLATFORM

set -eu

VERSION="${1:?usage: scripts/package.sh VERSION PLATFORM}"
PLATFORM="${2:?usage: scripts/package.sh VERSION PLATFORM}"
CMAKE_VERSION="${VERSION#v}"
case "$CMAKE_VERSION" in
    *[!0-9.]*|""|.*|*..*|*.) CMAKE_VERSION="" ;;
esac

case "$PLATFORM" in
    linux-x86_64|linux-aarch64|linux-armv6-gnueabihf|macos-aarch64) ;;
    *) echo "unknown PLATFORM: $PLATFORM" >&2; exit 2 ;;
esac

name="monoblok-${VERSION}-${PLATFORM}"

rm -rf build-package
cmake_args=(-DCMAKE_BUILD_TYPE=Release -DMONOBLOK_VERSION="${CMAKE_VERSION}")
if [[ -n "${MONOBLOK_GIT_COMMIT:-}" ]]; then
    cmake_args+=(-DMONOBLOK_GIT_COMMIT="$MONOBLOK_GIT_COMMIT")
fi
case "$PLATFORM" in
    macos-*) cmake_args+=(-DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)") ;;
esac
cmake -S . -B build-package "${cmake_args[@]}"
cmake --build build-package --target monoblok

mkdir -p "dist/${name}"
cp build-package/monoblok "dist/${name}/monoblok"
cp scripts/release-README.md "dist/${name}/README.md"
cp patchbay.edn "dist/${name}/"
cp scripts/bench.sh scripts/bench-with-nats-server.sh "dist/${name}/"
case "$PLATFORM" in
    linux-*)
        cp scripts/monoblok.service "dist/${name}/"
        cp scripts/install-systemd.sh "dist/${name}/"
        ;;
esac
cp -r examples "dist/${name}/"
tar -czf "dist/${name}.tar.gz" -C dist "${name}"

echo "packaged: dist/${name}.tar.gz"

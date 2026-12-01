#!/usr/bin/env bash
####################################################################################################################################
# Build pgBackRest for Windows
#
# Builds the Windows build environment (see Dockerfile), cross compiles pgbackrest.exe, and packages it as an MSI. Only Docker is
# required. The binary, the MSI, and their checksums are written to the output path (default build/windows/out), and the Windows
# port unit test is written to test/ in the output path.
#
# Usage: build/windows/build.sh [--debug] [<output path>]
#
# --debug builds with assertions and parameter logging enabled, which is useful for testing.
####################################################################################################################################
set -euo pipefail

BUILD_TYPE=release

if [ "${1:-}" = "--debug" ]; then
    BUILD_TYPE=debug
    shift
fi

REPO_PATH=$(cd "$(dirname "$0")/../.." && pwd)
OUT_PATH=${1:-${REPO_PATH}/build/windows/out}
IMAGE=pgbackrest/build-windows

mkdir -p "${OUT_PATH}"
OUT_PATH=$(cd "${OUT_PATH}" && pwd)

# MSI versions must be numeric so the suffix, e.g. dev, is only used in the file name
version_part() {
    sed -n "s/^#define PROJECT_VERSION_$1 *\(.*\)$/\1/p" "${REPO_PATH}/src/version.h" | tr -d '"'
}

VERSION=$(version_part MAJOR).$(version_part MINOR).$(version_part PATCH)
VERSION_FULL=${VERSION}$(version_part SUFFIX)

docker build -q -t "${IMAGE}" "${REPO_PATH}/build/windows" >/dev/null

docker run --rm -u "$(id -u):$(id -g)" -e PYTHONDONTWRITEBYTECODE=1 -v "${REPO_PATH}:/repo:ro" -v "${OUT_PATH}:/out" "${IMAGE}" \
    bash -ec "
        meson setup --cross-file /repo/build/windows/cross-x86_64-w64-mingw32.ini --buildtype=${BUILD_TYPE} -Dlibsystemd=disabled \
            /tmp/build /repo >/dev/null
        ninja -C /tmp/build src/pgbackrest.exe test/test-win32.exe

        if [ ${BUILD_TYPE} = release ]; then
            llvm-strip /tmp/build/src/pgbackrest.exe /tmp/build/test/test-win32.exe
        fi

        cp /tmp/build/src/pgbackrest.exe /out/pgbackrest.exe
        mkdir -p /out/test
        cp /tmp/build/test/test-win32.exe /out/test/test-win32.exe

        wixl -a x64 -D Version=${VERSION} -D VersionFull=${VERSION_FULL} -D BinPath=/out -D SourcePath=/repo \
            -o /out/pgbackrest-${VERSION_FULL}-x64.msi /repo/build/windows/pgbackrest.wxs

        # wixl omits the flag that removes the path entry on uninstall (- in the Environment table name) so add it
        cd /tmp && msiinfo export /out/pgbackrest-${VERSION_FULL}-x64.msi Environment > Environment.idt
        sed -i 's/\t=\*PATH\t/\t=-*PATH\t/' Environment.idt
        grep -q '=-\*PATH' Environment.idt
        msibuild /out/pgbackrest-${VERSION_FULL}-x64.msi -i Environment.idt

        cd /out && sha256sum pgbackrest.exe pgbackrest-${VERSION_FULL}-x64.msi > SHA256SUMS
    "

echo "built ${BUILD_TYPE} pgBackRest ${VERSION_FULL} for Windows in ${OUT_PATH}:"
ls -l "${OUT_PATH}"

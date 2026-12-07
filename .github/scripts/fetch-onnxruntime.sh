#!/bin/bash
# LAPSE - Language-Agnostic subtitle synchronization engine
# Copyright (C) 2026 Rasmus Stisen Jensen (rs-jensen)
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program. If not, see <https://www.gnu.org/licenses/>.
# Usage: fetch-onnxruntime.sh <target> <version> <dest>
set -e

TARGET=${1:?usage: fetch-onnxruntime.sh <target> <version> <dest>}
VERSION=${2:?usage: fetch-onnxruntime.sh <target> <version> <dest>}
DEST=${3:?usage: fetch-onnxruntime.sh <target> <version> <dest>}

MODEL_TAG=v6.2.1
MODEL_SHA=1a153a22f4509e292a94e67d6f9b85e8deb25b4988682b7e174c65279d8788e3

mkdir -p "$DEST"
DEST=$(cd "$DEST" && pwd)

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"

# the onnxruntime releases on GitHub return 404 now, NuGet has the same libraries
NUPKG="https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${VERSION}/microsoft.ml.onnxruntime.${VERSION}.nupkg"
RID=${TARGET/x86_64/x64}
RID=${RID/aarch64/arm64}

case "$TARGET" in
    win-*)
        curl -fsSL --retry 10 --retry-all-errors --retry-delay 30 --connect-timeout 20 -o ort.zip "$NUPKG"
        # MSYS2's unzip has been seen mangling this binary, likely a text mode line
        # ending conversion, so extract it with Windows' own tool instead
        pwsh=powershell.exe
        command -v "$pwsh" > /dev/null 2>&1 || pwsh="/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe"
        "$pwsh" -NoProfile -Command "Expand-Archive -LiteralPath '$(cygpath -w "$PWD/ort.zip")' -DestinationPath '$(cygpath -w "$PWD")' -Force"
        cp "runtimes/${RID}/native/onnxruntime.dll" "$DEST/onnxruntime.dll"
        ;;
    osx-*)
        curl -fsSL --retry 10 --retry-all-errors --retry-delay 30 --connect-timeout 20 -o ort.zip "$NUPKG"
        unzip -q ort.zip "runtimes/${RID}/native/libonnxruntime.dylib"
        cp "runtimes/${RID}/native/libonnxruntime.dylib" "$DEST/libonnxruntime.dylib"
        ;;
    linux-musl)
        CACHE=${ORT_CACHE:-$WORK/built}
        if [ ! -f "$CACHE/libonnxruntime.so.${VERSION}" ]; then
            [ "$VERSION" = 1.28.0 ] || { echo "No musl onnxruntime for $VERSION"; exit 1; }
            case "$(uname -m)" in
                x86_64) NAME=lapse-linux-musl-amd64 SHA=5b23d908043e42542260edf7b0c97d0eb86b78ae40ed4f0b8ba7798736929a37 ;;
                aarch64) NAME=lapse-linux-musl-arm64 SHA=a50e68c31ca9369c9dcd6333e6b1c30ed4df732dd9dd92232f4489cb9333c136 ;;
                *) echo "No musl onnxruntime for $(uname -m)"; exit 1 ;;
            esac
            curl -fsSL --retry 10 --retry-all-errors --retry-delay 30 --connect-timeout 20 -o ort.tgz \
                "https://github.com/Schwponaco-org/lapse/releases/download/v2.5.1/${NAME}.tar.gz"
            echo "${SHA}  ort.tgz" | sha256sum -c -
            tar xf ort.tgz "${NAME}/libonnxruntime.so"
            mkdir -p "$CACHE"
            cp "${NAME}/libonnxruntime.so" "$CACHE/libonnxruntime.so.${VERSION}"
        fi
        cp "$CACHE/libonnxruntime.so.${VERSION}" "$DEST/libonnxruntime.so"
        ;;
    linux-*)
        curl -fsSL --retry 10 --retry-all-errors --retry-delay 30 --connect-timeout 20 -o ort.zip "$NUPKG"
        unzip -q ort.zip "runtimes/${RID}/native/libonnxruntime.so"
        cp "runtimes/${RID}/native/libonnxruntime.so" "$DEST/libonnxruntime.so"
        ;;
    *)
        echo "Unknown onnxruntime target: $TARGET"
        exit 1
        ;;
esac

curl -fsSL --retry 10 --retry-all-errors --retry-delay 30 --connect-timeout 20 -o "$DEST/silero_vad.onnx" \
    "https://github.com/snakers4/silero-vad/raw/${MODEL_TAG}/src/silero_vad/data/silero_vad.onnx"

if command -v sha256sum > /dev/null; then
    echo "${MODEL_SHA}  ${DEST}/silero_vad.onnx" | sha256sum -c -
else
    echo "${MODEL_SHA}  ${DEST}/silero_vad.onnx" | shasum -a 256 -c -
fi

ls -la "$DEST"

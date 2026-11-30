#!/usr/bin/env bash
set -eu

if [ "$#" -ne 1 ]; then
    printf 'Usage: package-linux.sh BUILD_DIR\n' >&2
    exit 1
fi
build=$1
name=X-Speech-Listen-Linux-x86-64

temporary=$(mktemp -d)
trap 'rm -rf -- "$temporary"' EXIT
cmake --install "$build" --config Release --prefix "$temporary/stage" --component xsl
if [ ! -d "$temporary/stage" ]; then
    printf 'Build directory %s has no installable xsl component\n' "$build" >&2
    exit 1
fi
(
    cd "$temporary/stage"
    zip -qr -y "$temporary/$name.zip" .
)
mkdir -p dist

unzip -q "$temporary/$name.zip" -d "$temporary/check"
plugin="$temporary/check/X-Speech-Listen"
engine="$plugin/bin/xsl-engine"
checker="$temporary/check/tools/xsl-check"

test -f "$plugin/64/lin.xpl"
test -f "$temporary/check/X-Speech-Listen-Diagnostic/64/lin.xpl"
test -f "$plugin/bin/libggml-vulkan.so"
cmake "-DPLUGIN_DIR=$plugin" -P "$(dirname "$0")/check-locales.cmake"

"$checker" --engine "$engine" --probe
"$checker" --engine "$engine" --probe-microphone "$plugin/test-en.wav"
mv -- "$temporary/$name.zip" "dist/$name.zip"
(cd dist && sha256sum "$name.zip" > "$name.zip.sha256")

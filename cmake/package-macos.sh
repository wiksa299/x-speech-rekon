#!/usr/bin/env bash
set -eu

build=${1:?Usage: package-macos.sh BUILD_DIR}
name=X-Speech-Listen-macOS-arm64
temporary=$(mktemp -d)
trap 'rm -rf -- "$temporary"' EXIT
stage="$temporary/stage"
cmake --install "$build" --config Release --prefix "$stage" --component xsl

for binary in X-Speech-Listen/64/mac.xpl X-Speech-Listen-Diagnostic/64/mac.xpl \
    X-Speech-Listen/bin/xsl-engine.app tools/xsl-check; do
    codesign --force --sign - "$stage/$binary"
done
ditto -c -k "$stage" "$temporary/$name.zip"
check="$temporary/Test Listen été"
ditto -x -k "$temporary/$name.zip" "$check"

plugin="$check/X-Speech-Listen"
app="$plugin/bin/xsl-engine.app"
engine="$app/Contents/MacOS/xsl-engine"
test -s "$app/Contents/Resources/default.metallib"
verifier="$check/tools/xsl-check"
for binary in "$plugin/64/mac.xpl" "$check/X-Speech-Listen-Diagnostic/64/mac.xpl" "$engine" "$verifier"; do
    test "$(lipo -archs "$binary")" = arm64
    codesign --verify --strict "$binary"
done
codesign --verify --strict "$app"
plutil -extract NSMicrophoneUsageDescription raw "$app/Contents/Info.plist"
otool -L "$engine" | grep '/Metal.framework/'
cmake "-DPLUGIN_DIR=$plugin" -P "$(dirname "$0")/check-locales.cmake"
"$verifier" --engine "$engine" --probe
"$verifier" --engine "$engine" --probe-microphone "$plugin/test-en.wav"

# Hosted macOS VMs validate the package and CPU path. Metal inference needs a physical Mac.
mkdir "$temporary/models"
for profile in nemotron-3.5-asr-streaming-0.6b/Q6_K parakeet-tdt_ctc-110m/Q6_K gigaam-v4-e2e-rnnt/Q6_K \
    parakeet-ultra/Q6_K gigaam-multilingual-v2-e2e-rnnt/Q6_K granite-speech-5.0-470m-turboctc-multilingual/Q8_0; do
    set --
    if [ "$profile" = gigaam-v4-e2e-rnnt/Q6_K ]; then
        set -- --beam 3 --expect-ranked
    fi
    "$verifier" --engine "$engine" --catalog "$plugin/catalog.json" --models "$temporary/models" \
        --profile "$profile" --fetch --wav "$plugin/test-en.wav" --expect-reference --compute cpu "$@"
done

mkdir -p dist
mv -- "$temporary/$name.zip" "dist/$name.zip"
(cd dist && shasum -a 256 "$name.zip" > "$name.zip.sha256")

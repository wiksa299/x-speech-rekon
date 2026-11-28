#!/usr/bin/env bash
set -eu

build=${1:?Usage: package-linux.sh BUILD_DIR [cuda]}
variant=${2:-standard}
case "$variant" in
    standard) component=xsl; name=X-Speech-Listen-Linux-x86-64 ;;
    cuda) component=xsl-cuda; name=X-Speech-Listen-CUDA-Linux-x86-64 ;;
    *) printf 'Unknown package variant: %s\n' "$variant" >&2; exit 1 ;;
esac

temporary=$(mktemp -d)
trap 'rm -rf -- "$temporary"' EXIT
cmake --install "$build" --config Release --prefix "$temporary/stage" --component "$component"
if [ ! -d "$temporary/stage" ]; then
    printf 'Build directory %s has no installable %s component\n' "$build" "$component" >&2
    exit 1
fi
(
    cd "$temporary/stage"
    zip -qr -y "$temporary/$name.zip" .
)
mkdir -p dist

if [ "$variant" = cuda ]; then
    unzip -q dist/X-Speech-Listen-Linux-x86-64.zip -d "$temporary/check"
fi
unzip -qo "$temporary/$name.zip" -d "$temporary/check"
plugin="$temporary/check/X-Speech-Listen"
engine="$plugin/bin/xsl-engine"
checker="$temporary/check/tools/xsl-check"

if [ "$variant" = cuda ]; then
    test -f "$plugin/bin/libggml-cuda.so"
    dependencies=$(ldd "$plugin/bin/libggml-cuda.so")
    for library in cudart cublas cublasLt; do
        case "$dependencies" in
            *"lib$library.so."*" => $plugin/bin/lib$library.so."*) ;;
            *) printf 'CUDA module does not use the packaged lib%s\n%s\n' "$library" "$dependencies" >&2; exit 1 ;;
        esac
    done
else
    test -f "$plugin/64/lin.xpl"
    test -f "$temporary/check/X-Speech-Listen-Diagnostic/64/lin.xpl"
    test -f "$plugin/bin/libggml-vulkan.so"
    test ! -e "$plugin/bin/libggml-cuda.so"
    if LC_ALL=C readelf -d "$engine" "$plugin/bin/"*.so* |
        grep -E 'Shared library: \[lib(ggml-cuda|cuda|cudart|cublas(Lt)?)\.so'; then
        printf 'CUDA must remain an optional dependency\n' >&2
        exit 1
    fi
    cmake "-DPLUGIN_DIR=$plugin" -P "$(dirname "$0")/check-locales.cmake"
fi

"$checker" --engine "$engine" --probe
"$checker" --engine "$engine" --probe-microphone "$plugin/test-en.wav"
mv -- "$temporary/$name.zip" "dist/$name.zip"
(cd dist && sha256sum "$name.zip" > "$name.zip.sha256")

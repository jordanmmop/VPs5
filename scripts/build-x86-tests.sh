#!/usr/bin/env bash
# Builds the x86-64 test programs of tests/x86 and their llvm-objdump reference
# listings. The outputs are committed so that building and testing PS5 Virtual
# does not need Clang/LLD; rerun this script after changing a source.
# Requires: clang, ld.lld, llvm-objdump (LLVM 18 was used for the committed files).
set -euo pipefail
cd "$(dirname "$0")/../tests/x86"
CLANG=${CLANG:-clang}
LLD=${LLD:-ld.lld}
OBJDUMP=${OBJDUMP:-llvm-objdump}
mkdir -p bin expected build

# Freestanding, Zen 2 (the PS5 CPU microarchitecture), no unwind tables, no
# build-id / ident so the output is reproducible.
CFLAGS=(--target=x86_64-unknown-none-elf -march=znver2 -O2 -ffreestanding -fno-builtin -nostdlib
        -fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-ident
        -ffile-prefix-map="$PWD"=.)

for prog in hello fibonacci relocations simd benchmark fault spin heap tls threads parallel deadlock threadfault syscalls \
            vector calls gpu shaders rdna compute graphics scene3d gbuffer sampling mipmaps derivatives; do
    for kind in static pie; do
        if [ "$kind" = static ]; then
            pic=(-fno-pic); ldflags=(-static)
        else
            pic=(-fpie); ldflags=(-pie --no-dynamic-linker)
        fi
        "$CLANG" "${CFLAGS[@]}" "${pic[@]}" -c "src/$prog.c" -o "build/$prog-$kind.o"
        "$CLANG" "${CFLAGS[@]}" "${pic[@]}" -c src/runtime.c -o "build/runtime-$kind.o"
        "$LLD" "${ldflags[@]}" -e _start --build-id=none -z noexecstack \
            -o "bin/$prog-$kind.elf" "build/$prog-$kind.o" "build/runtime-$kind.o"
        # Reference listing (Intel syntax) used by the decoder comparison test.
        "$OBJDUMP" -d -M intel --no-leading-headers "bin/$prog-$kind.elf" > "expected/$prog-$kind.objdump.txt"
    done
done
rm -rf build
"$CLANG" --version | head -1 > bin/TOOLCHAIN.txt
"$LLD" --version >> bin/TOOLCHAIN.txt
echo "Programmes x86-64 de test regeneres dans tests/x86/bin et tests/x86/expected"

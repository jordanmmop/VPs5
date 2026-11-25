#!/usr/bin/env bash
# Regenerates the embedded SPIR-V headers from the GLSL sources.
# Requires glslangValidator (Vulkan SDK or the glslang-tools package).
set -euo pipefail
cd "$(dirname "$0")/../src/graphics/shaders"
mkdir -p generated
glslangValidator -V --target-env vulkan1.0 --vn kFrameVertSpv -o generated/frame.vert.h frame.vert
glslangValidator -V --target-env vulkan1.0 --vn kFrameFragSpv -o generated/frame.frag.h frame.frag
echo "SPIR-V regenere dans src/graphics/shaders/generated/"

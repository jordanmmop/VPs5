#!/usr/bin/env bash
# Regenerates the embedded SPIR-V headers from the GLSL sources.
# Requires glslangValidator (Vulkan SDK or the glslang-tools package).
set -euo pipefail
cd "$(dirname "$0")/../src/graphics/shaders"
mkdir -p generated
glslangValidator -V --target-env vulkan1.0 --vn kFrameVertSpv -o generated/frame.vert.h frame.vert
glslangValidator -V --target-env vulkan1.0 --vn kFrameFragSpv -o generated/frame.frag.h frame.frag
echo "SPIR-V regenere dans src/graphics/shaders/generated/"
# Graphics command processor (v0.8): triangles of the PVG commands.
cd ../../gpu/shaders
mkdir -p generated
glslangValidator -V --target-env vulkan1.0 --vn kTriangleVertSpv -o generated/triangle.vert.h triangle.vert
glslangValidator -V --target-env vulkan1.0 --vn kTriangleFlatFragSpv -o generated/triangle_flat.frag.h triangle_flat.frag
glslangValidator -V --target-env vulkan1.0 --vn kTriangleSmoothFragSpv -o generated/triangle_smooth.frag.h triangle_smooth.frag
glslangValidator -V --target-env vulkan1.0 --vn kProgramVertSpv -o generated/program.vert.h program.vert
echo "SPIR-V regenere dans src/gpu/shaders/generated/"

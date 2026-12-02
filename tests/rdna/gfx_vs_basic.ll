; Vertex shader (graphics pipeline, v0.12): vertex k = 12 floats of buffer 0 at 48 * k: position x, y, z, w
; (clip coordinates), colour r, g, b, a, texture coordinates u, v. Exports pos0 = the position, param0 = the
; colour, param1 = (u, v, 0, 1).
declare <4 x float> @llvm.amdgcn.raw.buffer.load.v4f32(<4 x i32>, i32, i32, i32)
declare <2 x float> @llvm.amdgcn.raw.buffer.load.v2f32(<4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
define amdgpu_vs void @main(<4 x i32> inreg %b0, <4 x i32> inreg %b1, <4 x i32> inreg %b2, <4 x i32> inreg %b3, i32 %vid) {
  %off = mul i32 %vid, 48
  %p = call <4 x float> @llvm.amdgcn.raw.buffer.load.v4f32(<4 x i32> %b0, i32 %off, i32 0, i32 0)
  %o1 = add i32 %off, 16
  %c = call <4 x float> @llvm.amdgcn.raw.buffer.load.v4f32(<4 x i32> %b0, i32 %o1, i32 0, i32 0)
  %o2 = add i32 %off, 32
  %t = call <2 x float> @llvm.amdgcn.raw.buffer.load.v2f32(<4 x i32> %b0, i32 %o2, i32 0, i32 0)
  %x = extractelement <4 x float> %p, i32 0
  %y = extractelement <4 x float> %p, i32 1
  %z = extractelement <4 x float> %p, i32 2
  %w = extractelement <4 x float> %p, i32 3
  %r = extractelement <4 x float> %c, i32 0
  %g = extractelement <4 x float> %c, i32 1
  %b = extractelement <4 x float> %c, i32 2
  %a = extractelement <4 x float> %c, i32 3
  %u = extractelement <2 x float> %t, i32 0
  %v = extractelement <2 x float> %t, i32 1
  call void @llvm.amdgcn.exp.f32(i32 12, i32 15, float %x, float %y, float %z, float %w, i1 true, i1 false)
  call void @llvm.amdgcn.exp.f32(i32 32, i32 15, float %r, float %g, float %b, float %a, i1 false, i1 false)
  call void @llvm.amdgcn.exp.f32(i32 33, i32 15, float %u, float %v, float 0.0, float 1.0, i1 false, i1 false)
  ret void
}

; Vertex shader (graphics pipeline, v0.12): the same vertices as gfx_vs_basic, position (x, y, z, 1)
; multiplied by the 4 x 4 matrix of buffer 1 (rows, 16 floats read by s_buffer_load): perspective (w != 1).
declare <4 x float> @llvm.amdgcn.raw.buffer.load.v4f32(<4 x i32>, i32, i32, i32)
declare <2 x float> @llvm.amdgcn.raw.buffer.load.v2f32(<4 x i32>, i32, i32, i32)
declare <16 x i32> @llvm.amdgcn.s.buffer.load.v16i32(<4 x i32>, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
define amdgpu_vs void @main(<4 x i32> inreg %b0, <4 x i32> inreg %b1, <4 x i32> inreg %b2, <4 x i32> inreg %b3, i32 %vid) {
  %off = mul i32 %vid, 48
  %p = call <4 x float> @llvm.amdgcn.raw.buffer.load.v4f32(<4 x i32> %b0, i32 %off, i32 0, i32 0)
  %o1 = add i32 %off, 16
  %c = call <4 x float> @llvm.amdgcn.raw.buffer.load.v4f32(<4 x i32> %b0, i32 %o1, i32 0, i32 0)
  %o2 = add i32 %off, 32
  %t = call <2 x float> @llvm.amdgcn.raw.buffer.load.v2f32(<4 x i32> %b0, i32 %o2, i32 0, i32 0)
  %mi = call <16 x i32> @llvm.amdgcn.s.buffer.load.v16i32(<4 x i32> %b1, i32 0, i32 0)
  %m = bitcast <16 x i32> %mi to <16 x float>
  %x = extractelement <4 x float> %p, i32 0
  %y = extractelement <4 x float> %p, i32 1
  %z = extractelement <4 x float> %p, i32 2
  %m0 = extractelement <16 x float> %m, i32 0
  %m1 = extractelement <16 x float> %m, i32 1
  %m2 = extractelement <16 x float> %m, i32 2
  %m3 = extractelement <16 x float> %m, i32 3
  %m4 = extractelement <16 x float> %m, i32 4
  %m5 = extractelement <16 x float> %m, i32 5
  %m6 = extractelement <16 x float> %m, i32 6
  %m7 = extractelement <16 x float> %m, i32 7
  %m8 = extractelement <16 x float> %m, i32 8
  %m9 = extractelement <16 x float> %m, i32 9
  %m10 = extractelement <16 x float> %m, i32 10
  %m11 = extractelement <16 x float> %m, i32 11
  %m12 = extractelement <16 x float> %m, i32 12
  %m13 = extractelement <16 x float> %m, i32 13
  %m14 = extractelement <16 x float> %m, i32 14
  %m15 = extractelement <16 x float> %m, i32 15
  %a0 = fmul float %m0, %x
  %a1 = fmul float %m1, %y
  %a2 = fmul float %m2, %z
  %s0 = fadd float %a0, %a1
  %s1 = fadd float %s0, %a2
  %cx = fadd float %s1, %m3
  %b0x = fmul float %m4, %x
  %b1x = fmul float %m5, %y
  %b2x = fmul float %m6, %z
  %u0 = fadd float %b0x, %b1x
  %u1 = fadd float %u0, %b2x
  %cy = fadd float %u1, %m7
  %d0 = fmul float %m8, %x
  %d1 = fmul float %m9, %y
  %d2 = fmul float %m10, %z
  %e0 = fadd float %d0, %d1
  %e1 = fadd float %e0, %d2
  %cz = fadd float %e1, %m11
  %f0 = fmul float %m12, %x
  %f1 = fmul float %m13, %y
  %f2 = fmul float %m14, %z
  %g0 = fadd float %f0, %f1
  %g1 = fadd float %g0, %f2
  %cw = fadd float %g1, %m15
  %r = extractelement <4 x float> %c, i32 0
  %g = extractelement <4 x float> %c, i32 1
  %b = extractelement <4 x float> %c, i32 2
  %a = extractelement <4 x float> %c, i32 3
  %u = extractelement <2 x float> %t, i32 0
  %v = extractelement <2 x float> %t, i32 1
  call void @llvm.amdgcn.exp.f32(i32 12, i32 15, float %cx, float %cy, float %cz, float %cw, i1 true, i1 false)
  call void @llvm.amdgcn.exp.f32(i32 32, i32 15, float %r, float %g, float %b, float %a, i1 false, i1 false)
  call void @llvm.amdgcn.exp.f32(i32 33, i32 15, float %u, float %v, float 0.0, float 1.0, i1 false, i1 false)
  ret void
}

; Pixel shader with export (v0.15): texture coordinates (param1, perspective) scaled, s = u * c0 + c1,
; t = v * c2 + c3; A = image_sample_l (LOD c4) of texture 1 with the sampler of slot 1, B = image_sample_lz of
; texture 2 with the sampler of slot 2 at (t, s); mrt0 = (A.r * r, A.g * g, B.b * b, B.a) with the interpolated
; colour (param0): LLVM reads only the channels used (dmask 0x3 and 0xc).
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
declare <4 x float> @llvm.amdgcn.image.sample.l.2d.v4f32.f32(i32, float, float, float, <8 x i32>, <4 x i32>, i1, i32, i32)
declare <4 x float> @llvm.amdgcn.image.sample.lz.2d.v4f32.f32(i32, float, float, <8 x i32>, <4 x i32>, i1, i32, i32)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center) #0 {
  %i = extractelement <2 x float> %persp_center, i32 0
  %j = extractelement <2 x float> %persp_center, i32 1
  %u1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 1, i32 %prim)
  %u = call float @llvm.amdgcn.interp.p2(float %u1, float %j, i32 0, i32 1, i32 %prim)
  %v1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 1, i32 %prim)
  %v = call float @llvm.amdgcn.interp.p2(float %v1, float %j, i32 1, i32 1, i32 %prim)
  %k0 = bitcast i32 %c0 to float
  %k1 = bitcast i32 %c1 to float
  %k2 = bitcast i32 %c2 to float
  %k3 = bitcast i32 %c3 to float
  %lod = bitcast i32 %c4 to float
  %us = fmul float %u, %k0
  %s = fadd float %us, %k1
  %vs = fmul float %v, %k2
  %t = fadd float %vs, %k3
  %s1 = shufflevector <8 x i32> %t1, <8 x i32> poison, <4 x i32> <i32 4, i32 5, i32 6, i32 7>
  %s2 = shufflevector <8 x i32> %t2, <8 x i32> poison, <4 x i32> <i32 4, i32 5, i32 6, i32 7>
  %ta = call <4 x float> @llvm.amdgcn.image.sample.l.2d.v4f32.f32(i32 15, float %s, float %t, float %lod, <8 x i32> %t1, <4 x i32> %s1, i1 false, i32 0, i32 0)
  %tb = call <4 x float> @llvm.amdgcn.image.sample.lz.2d.v4f32.f32(i32 15, float %t, float %s, <8 x i32> %t2, <4 x i32> %s2, i1 false, i32 0, i32 0)
  %r1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 0, i32 %prim)
  %r = call float @llvm.amdgcn.interp.p2(float %r1, float %j, i32 0, i32 0, i32 %prim)
  %g1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 0, i32 %prim)
  %g = call float @llvm.amdgcn.interp.p2(float %g1, float %j, i32 1, i32 0, i32 %prim)
  %b1 = call float @llvm.amdgcn.interp.p1(float %i, i32 2, i32 0, i32 %prim)
  %b = call float @llvm.amdgcn.interp.p2(float %b1, float %j, i32 2, i32 0, i32 %prim)
  %ar = extractelement <4 x float> %ta, i32 0
  %ag = extractelement <4 x float> %ta, i32 1
  %bb = extractelement <4 x float> %tb, i32 2
  %ba = extractelement <4 x float> %tb, i32 3
  %or = fmul float %ar, %r
  %og = fmul float %ag, %g
  %ob = fmul float %bb, %b
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %or, float %og, float %ob, float %ba, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="2" }

; Pixel shader with export (v0.16): image_sample (implicit level of detail: LLVM enters the whole quad mode,
; s_wqm_b32, so the helper lanes compute their coordinates) of texture 0 with the sampler of slot 0, at the
; texture coordinates (param1, perspective) scaled: s = u * c0 + c1, t = v * c2 + c3. mrt0 = the texel as
; sampled: the difference with Vulkan is the sampler's (level of detail, levels, filters) alone.
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
declare <4 x float> @llvm.amdgcn.image.sample.2d.v4f32.f32(i32, float, float, <8 x i32>, <4 x i32>, i1, i32, i32)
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
  %us = fmul float %u, %k0
  %s = fadd float %us, %k1
  %vs = fmul float %v, %k2
  %t = fadd float %vs, %k3
  %smp = shufflevector <8 x i32> %t0, <8 x i32> poison, <4 x i32> <i32 4, i32 5, i32 6, i32 7>
  %tex = call <4 x float> @llvm.amdgcn.image.sample.2d.v4f32.f32(i32 15, float %s, float %t, <8 x i32> %t0, <4 x i32> %smp, i1 false, i32 0, i32 0)
  %r = extractelement <4 x float> %tex, i32 0
  %g = extractelement <4 x float> %tex, i32 1
  %b = extractelement <4 x float> %tex, i32 2
  %a = extractelement <4 x float> %tex, i32 3
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %r, float %g, float %b, float %a, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="2" }

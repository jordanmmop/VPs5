; Pixel shader with export (graphics pipeline, v0.12): texture coordinates (param1) interpolated, texel of
; texture 0 (nearest, coordinates floor(u * width), floor(v * height) of its descriptor), multiplied by the
; interpolated colour (param0).
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
declare <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32, i32, i32, <8 x i32>, i32, i32)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center) #0 {
  %i = extractelement <2 x float> %persp_center, i32 0
  %j = extractelement <2 x float> %persp_center, i32 1
  %u1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 1, i32 %prim)
  %u = call float @llvm.amdgcn.interp.p2(float %u1, float %j, i32 0, i32 1, i32 %prim)
  %v1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 1, i32 %prim)
  %v = call float @llvm.amdgcn.interp.p2(float %v1, float %j, i32 1, i32 1, i32 %prim)
  %wi = extractelement <8 x i32> %t0, i32 1
  %hi = extractelement <8 x i32> %t0, i32 2
  %wf = uitofp i32 %wi to float
  %hf = uitofp i32 %hi to float
  %us = fmul float %u, %wf
  %vs = fmul float %v, %hf
  %ui = fptosi float %us to i32
  %vi = fptosi float %vs to i32
  %tex = call <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32 15, i32 %ui, i32 %vi, <8 x i32> %t0, i32 0, i32 0)
  %r1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 0, i32 %prim)
  %r = call float @llvm.amdgcn.interp.p2(float %r1, float %j, i32 0, i32 0, i32 %prim)
  %g1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 0, i32 %prim)
  %g = call float @llvm.amdgcn.interp.p2(float %g1, float %j, i32 1, i32 0, i32 %prim)
  %b1 = call float @llvm.amdgcn.interp.p1(float %i, i32 2, i32 0, i32 %prim)
  %b = call float @llvm.amdgcn.interp.p2(float %b1, float %j, i32 2, i32 0, i32 %prim)
  %tr = extractelement <4 x float> %tex, i32 0
  %tg = extractelement <4 x float> %tex, i32 1
  %tb = extractelement <4 x float> %tex, i32 2
  %ta = extractelement <4 x float> %tex, i32 3
  %or = fmul float %tr, %r
  %og = fmul float %tg, %g
  %ob = fmul float %tb, %b
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %or, float %og, float %ob, float %ta, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="2" }

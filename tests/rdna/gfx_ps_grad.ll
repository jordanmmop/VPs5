; Pixel shader with export (v0.17): image_sample_d, the derivatives given. s = u c0 + c1, t = v c2 + c3 (param1
; interpolated in perspective, as gfx_ps_mip); their fine derivatives by DPP quad_perm in whole quad mode, then
; dsdx = ddx(s) c4 + c6, dtdx = ddx(t) c4, dsdy = ddy(s) c5, dtdy = ddy(t) c5 + c7 (c4 = c5 = 0: constant derivatives,
; the same level of detail everywhere). mrt0 = texture 0 sampled there with the sampler of slot 0.
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
declare i32 @llvm.amdgcn.mov.dpp.i32(i32, i32, i32, i32, i1)
declare i32 @llvm.amdgcn.update.dpp.i32(i32, i32, i32, i32, i32, i1)
declare float @llvm.amdgcn.wqm.f32(float)
declare i32 @llvm.amdgcn.ds.swizzle(i32, i32)
declare <4 x float> @llvm.amdgcn.image.sample.d.2d.v4f32.f32.f32(i32, float, float, float, float, float, float, <8 x i32>, <4 x i32>, i1, i32, i32)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center, <2 x float> %persp_centroid, <3 x float> %persp_pull, <2 x float> %linear_sample, <2 x float> %linear_center, <2 x float> %linear_centroid, float %line_stipple, float %pos_x, float %pos_y) #0 {
  %k0 = bitcast i32 %c0 to float
  %k1 = bitcast i32 %c1 to float
  %k2 = bitcast i32 %c2 to float
  %k3 = bitcast i32 %c3 to float
  %k4 = bitcast i32 %c4 to float
  %k5 = bitcast i32 %c5 to float
  %k6 = bitcast i32 %c6 to float
  %k7 = bitcast i32 %c7 to float
  %i = extractelement <2 x float> %persp_center, i32 0
  %j = extractelement <2 x float> %persp_center, i32 1
  %u1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 1, i32 %prim)
  %u = call float @llvm.amdgcn.interp.p2(float %u1, float %j, i32 0, i32 1, i32 %prim)
  %v1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 1, i32 %prim)
  %v = call float @llvm.amdgcn.interp.p2(float %v1, float %j, i32 1, i32 1, i32 %prim)
  %us = fmul float %u, %k0
  %s = fadd float %us, %k1
  %vs = fmul float %v, %k2
  %t = fadd float %vs, %k3
  %s.bits = bitcast float %s to i32
  %t.bits = bitcast float %t to i32
  %sdx.h.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %s.bits, i32 245, i32 15, i32 15, i1 true)
  %sdx.h = bitcast i32 %sdx.h.i to float
  %sdx.l.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %s.bits, i32 160, i32 15, i32 15, i1 true)
  %sdx.l = bitcast i32 %sdx.l.i to float
  %sdx.d = fsub float %sdx.h, %sdx.l
  %sdx = call float @llvm.amdgcn.wqm.f32(float %sdx.d)
  %tdx.h.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %t.bits, i32 245, i32 15, i32 15, i1 true)
  %tdx.h = bitcast i32 %tdx.h.i to float
  %tdx.l.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %t.bits, i32 160, i32 15, i32 15, i1 true)
  %tdx.l = bitcast i32 %tdx.l.i to float
  %tdx.d = fsub float %tdx.h, %tdx.l
  %tdx = call float @llvm.amdgcn.wqm.f32(float %tdx.d)
  %sdy.h.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %s.bits, i32 238, i32 15, i32 15, i1 true)
  %sdy.h = bitcast i32 %sdy.h.i to float
  %sdy.l.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %s.bits, i32 68, i32 15, i32 15, i1 true)
  %sdy.l = bitcast i32 %sdy.l.i to float
  %sdy.d = fsub float %sdy.h, %sdy.l
  %sdy = call float @llvm.amdgcn.wqm.f32(float %sdy.d)
  %tdy.h.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %t.bits, i32 238, i32 15, i32 15, i1 true)
  %tdy.h = bitcast i32 %tdy.h.i to float
  %tdy.l.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %t.bits, i32 68, i32 15, i32 15, i1 true)
  %tdy.l = bitcast i32 %tdy.l.i to float
  %tdy.d = fsub float %tdy.h, %tdy.l
  %tdy = call float @llvm.amdgcn.wqm.f32(float %tdy.d)
  %g0 = fmul float %sdx, %k4
  %dsdx = fadd float %g0, %k6
  %dtdx = fmul float %tdx, %k4
  %dsdy = fmul float %sdy, %k5
  %g3 = fmul float %tdy, %k5
  %dtdy = fadd float %g3, %k7
  %smp = shufflevector <8 x i32> %t0, <8 x i32> poison, <4 x i32> <i32 4, i32 5, i32 6, i32 7>
  %tex = call <4 x float> @llvm.amdgcn.image.sample.d.2d.v4f32.f32.f32(i32 15, float %dsdx, float %dtdx, float %dsdy, float %dtdy, float %s, float %t, <8 x i32> %t0, <4 x i32> %smp, i1 false, i32 0, i32 0)
  %r = extractelement <4 x float> %tex, i32 0
  %g = extractelement <4 x float> %tex, i32 1
  %b = extractelement <4 x float> %tex, i32 2
  %a = extractelement <4 x float> %tex, i32 3
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %r, float %g, float %b, float %a, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="0x0322" }

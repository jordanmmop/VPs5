; Pixel shader with export (v0.17): derivatives as LLVM writes them, DPP quad_perm in whole quad mode (llvm.amdgcn.wqm:
; s_wqm_b32, the helper lanes compute their values too). f = (x x) c0 + y c1 from the pixel centre (POS_X/Y_FLOAT,
; exact in both renderers), u = param1.x interpolated in perspective. Fine derivatives of f: mrt0 = ddx (the right lane
; of the row minus its left lane, quad_perm [1,1,3,3] - [0,0,2,2]), mrt1 = ddy (bottom minus top of the column,
; [2,3,2,3] - [0,1,0,1]); coarse derivatives of u: mrt2 = ddx (TR - TL), mrt3 = ddy (BL - TL). Each exported as its
; 32 bits in 4 bytes (channel k = byte k / 255): the image holds the exact float.
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
declare i32 @llvm.amdgcn.mov.dpp.i32(i32, i32, i32, i32, i1)
declare i32 @llvm.amdgcn.update.dpp.i32(i32, i32, i32, i32, i32, i1)
declare float @llvm.amdgcn.wqm.f32(float)
declare i32 @llvm.amdgcn.ds.swizzle(i32, i32)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center, <2 x float> %persp_centroid, <3 x float> %persp_pull, <2 x float> %linear_sample, <2 x float> %linear_center, <2 x float> %linear_centroid, float %line_stipple, float %pos_x, float %pos_y) #0 {
  %k0 = bitcast i32 %c0 to float
  %k1 = bitcast i32 %c1 to float
  %i = extractelement <2 x float> %persp_center, i32 0
  %j = extractelement <2 x float> %persp_center, i32 1
  %u1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 1, i32 %prim)
  %u = call float @llvm.amdgcn.interp.p2(float %u1, float %j, i32 0, i32 1, i32 %prim)
  %xx = fmul float %pos_x, %pos_x
  %a = fmul float %xx, %k0
  %b = fmul float %pos_y, %k1
  %f = fadd float %a, %b
  %f.bits = bitcast float %f to i32
  %u.bits = bitcast float %u to i32
  %fdx.h.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %f.bits, i32 245, i32 15, i32 15, i1 true)
  %fdx.h = bitcast i32 %fdx.h.i to float
  %fdx.l.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %f.bits, i32 160, i32 15, i32 15, i1 true)
  %fdx.l = bitcast i32 %fdx.l.i to float
  %fdx.d = fsub float %fdx.h, %fdx.l
  %fdx = call float @llvm.amdgcn.wqm.f32(float %fdx.d)
  %fdy.h.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %f.bits, i32 238, i32 15, i32 15, i1 true)
  %fdy.h = bitcast i32 %fdy.h.i to float
  %fdy.l.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %f.bits, i32 68, i32 15, i32 15, i1 true)
  %fdy.l = bitcast i32 %fdy.l.i to float
  %fdy.d = fsub float %fdy.h, %fdy.l
  %fdy = call float @llvm.amdgcn.wqm.f32(float %fdy.d)
  %udx.h.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %u.bits, i32 85, i32 15, i32 15, i1 true)
  %udx.h = bitcast i32 %udx.h.i to float
  %udx.l.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %u.bits, i32 0, i32 15, i32 15, i1 true)
  %udx.l = bitcast i32 %udx.l.i to float
  %udx.d = fsub float %udx.h, %udx.l
  %udx = call float @llvm.amdgcn.wqm.f32(float %udx.d)
  %udy.h.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %u.bits, i32 170, i32 15, i32 15, i1 true)
  %udy.h = bitcast i32 %udy.h.i to float
  %udy.l.i = call i32 @llvm.amdgcn.mov.dpp.i32(i32 %u.bits, i32 0, i32 15, i32 15, i1 true)
  %udy.l = bitcast i32 %udy.l.i to float
  %udy.d = fsub float %udy.h, %udy.l
  %udy = call float @llvm.amdgcn.wqm.f32(float %udy.d)
  %m0.w = bitcast float %fdx to i32
  %m0.s0 = lshr i32 %m0.w, 0
  %m0.b0 = and i32 %m0.s0, 255
  %m0.f0 = uitofp i32 %m0.b0 to float
  %m0.0 = fmul float %m0.f0, 0x3F70101020000000
  %m0.s1 = lshr i32 %m0.w, 8
  %m0.b1 = and i32 %m0.s1, 255
  %m0.f1 = uitofp i32 %m0.b1 to float
  %m0.1 = fmul float %m0.f1, 0x3F70101020000000
  %m0.s2 = lshr i32 %m0.w, 16
  %m0.b2 = and i32 %m0.s2, 255
  %m0.f2 = uitofp i32 %m0.b2 to float
  %m0.2 = fmul float %m0.f2, 0x3F70101020000000
  %m0.s3 = lshr i32 %m0.w, 24
  %m0.b3 = and i32 %m0.s3, 255
  %m0.f3 = uitofp i32 %m0.b3 to float
  %m0.3 = fmul float %m0.f3, 0x3F70101020000000
  %m1.w = bitcast float %fdy to i32
  %m1.s0 = lshr i32 %m1.w, 0
  %m1.b0 = and i32 %m1.s0, 255
  %m1.f0 = uitofp i32 %m1.b0 to float
  %m1.0 = fmul float %m1.f0, 0x3F70101020000000
  %m1.s1 = lshr i32 %m1.w, 8
  %m1.b1 = and i32 %m1.s1, 255
  %m1.f1 = uitofp i32 %m1.b1 to float
  %m1.1 = fmul float %m1.f1, 0x3F70101020000000
  %m1.s2 = lshr i32 %m1.w, 16
  %m1.b2 = and i32 %m1.s2, 255
  %m1.f2 = uitofp i32 %m1.b2 to float
  %m1.2 = fmul float %m1.f2, 0x3F70101020000000
  %m1.s3 = lshr i32 %m1.w, 24
  %m1.b3 = and i32 %m1.s3, 255
  %m1.f3 = uitofp i32 %m1.b3 to float
  %m1.3 = fmul float %m1.f3, 0x3F70101020000000
  %m2.w = bitcast float %udx to i32
  %m2.s0 = lshr i32 %m2.w, 0
  %m2.b0 = and i32 %m2.s0, 255
  %m2.f0 = uitofp i32 %m2.b0 to float
  %m2.0 = fmul float %m2.f0, 0x3F70101020000000
  %m2.s1 = lshr i32 %m2.w, 8
  %m2.b1 = and i32 %m2.s1, 255
  %m2.f1 = uitofp i32 %m2.b1 to float
  %m2.1 = fmul float %m2.f1, 0x3F70101020000000
  %m2.s2 = lshr i32 %m2.w, 16
  %m2.b2 = and i32 %m2.s2, 255
  %m2.f2 = uitofp i32 %m2.b2 to float
  %m2.2 = fmul float %m2.f2, 0x3F70101020000000
  %m2.s3 = lshr i32 %m2.w, 24
  %m2.b3 = and i32 %m2.s3, 255
  %m2.f3 = uitofp i32 %m2.b3 to float
  %m2.3 = fmul float %m2.f3, 0x3F70101020000000
  %m3.w = bitcast float %udy to i32
  %m3.s0 = lshr i32 %m3.w, 0
  %m3.b0 = and i32 %m3.s0, 255
  %m3.f0 = uitofp i32 %m3.b0 to float
  %m3.0 = fmul float %m3.f0, 0x3F70101020000000
  %m3.s1 = lshr i32 %m3.w, 8
  %m3.b1 = and i32 %m3.s1, 255
  %m3.f1 = uitofp i32 %m3.b1 to float
  %m3.1 = fmul float %m3.f1, 0x3F70101020000000
  %m3.s2 = lshr i32 %m3.w, 16
  %m3.b2 = and i32 %m3.s2, 255
  %m3.f2 = uitofp i32 %m3.b2 to float
  %m3.2 = fmul float %m3.f2, 0x3F70101020000000
  %m3.s3 = lshr i32 %m3.w, 24
  %m3.b3 = and i32 %m3.s3, 255
  %m3.f3 = uitofp i32 %m3.b3 to float
  %m3.3 = fmul float %m3.f3, 0x3F70101020000000
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %m0.0, float %m0.1, float %m0.2, float %m0.3, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 1, i32 15, float %m1.0, float %m1.1, float %m1.2, float %m1.3, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 2, i32 15, float %m2.0, float %m2.1, float %m2.2, float %m2.3, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 3, i32 15, float %m3.0, float %m3.1, float %m3.2, float %m3.3, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="0x0322" }

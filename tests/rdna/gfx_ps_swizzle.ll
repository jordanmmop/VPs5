; Pixel shader with export (v0.17): exchanges inside the quads in exact mode (no whole quad mode: the helper lanes stay
; outside EXEC, as for every pixel shader that does not ask for it). n = 1 + (x mod 16) + 16 (y mod 8), from the pixel
; centre (1 to 128). mrt0 = (r, g, b, a) / 255 with r = ds_swizzle_b32 QUAD_PERM(1,0,3,2) of n (0 when the lane read is
; inactive), g = ds_swizzle_b32 QUAD_PERM(3,3,0,0), b = DPP quad_perm [2,3,0,1] without bound_ctrl (the lane keeps c0
; when the lane read is inactive), a = DPP quad_perm [3,2,1,0] with bound_ctrl (0 then).
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
declare i32 @llvm.amdgcn.mov.dpp.i32(i32, i32, i32, i32, i1)
declare i32 @llvm.amdgcn.update.dpp.i32(i32, i32, i32, i32, i32, i1)
declare float @llvm.amdgcn.wqm.f32(float)
declare i32 @llvm.amdgcn.ds.swizzle(i32, i32)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center, <2 x float> %persp_centroid, <3 x float> %persp_pull, <2 x float> %linear_sample, <2 x float> %linear_center, <2 x float> %linear_centroid, float %line_stipple, float %pos_x, float %pos_y) #0 {
  %xi = fptoui float %pos_x to i32
  %yi = fptoui float %pos_y to i32
  %xm = and i32 %xi, 15
  %ym = and i32 %yi, 7
  %ys = shl i32 %ym, 4
  %n0 = or i32 %xm, %ys
  %n = add i32 %n0, 1
  %r = call i32 @llvm.amdgcn.ds.swizzle(i32 %n, i32 32945)
  %g = call i32 @llvm.amdgcn.ds.swizzle(i32 %n, i32 32783)
  %b = call i32 @llvm.amdgcn.update.dpp.i32(i32 %c0, i32 %n, i32 78, i32 15, i32 15, i1 false)
  %a = call i32 @llvm.amdgcn.update.dpp.i32(i32 0, i32 %n, i32 27, i32 15, i32 15, i1 true)
  %rf = uitofp i32 %r to float
  %gf = uitofp i32 %g to float
  %bf = uitofp i32 %b to float
  %af = uitofp i32 %a to float
  %r1 = fmul float %rf, 0x3F70101020000000
  %g1 = fmul float %gf, 0x3F70101020000000
  %b1 = fmul float %bf, 0x3F70101020000000
  %a1 = fmul float %af, 0x3F70101020000000
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %r1, float %g1, float %b1, float %a1, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="0x0322" }

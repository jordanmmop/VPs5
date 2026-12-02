; Pixel shader with export (graphics pipeline, v0.12): pixel centre (POS_X_FLOAT, POS_Y_FLOAT) and linear
; interpolation (LINEAR_CENTER, without perspective) of param0: a checkerboard of 8 x 8 pixels, the colour
; or its complement.
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center, <2 x float> %persp_centroid, <3 x float> %persp_pull, <2 x float> %linear_sample, <2 x float> %linear_center, <2 x float> %linear_centroid, float %line_stipple, float %pos_x, float %pos_y) #0 {
  %i = extractelement <2 x float> %linear_center, i32 0
  %j = extractelement <2 x float> %linear_center, i32 1
  %r1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 0, i32 %prim)
  %r = call float @llvm.amdgcn.interp.p2(float %r1, float %j, i32 0, i32 0, i32 %prim)
  %g1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 0, i32 %prim)
  %g = call float @llvm.amdgcn.interp.p2(float %g1, float %j, i32 1, i32 0, i32 %prim)
  %b1 = call float @llvm.amdgcn.interp.p1(float %i, i32 2, i32 0, i32 %prim)
  %b = call float @llvm.amdgcn.interp.p2(float %b1, float %j, i32 2, i32 0, i32 %prim)
  %xi = fptosi float %pos_x to i32
  %yi = fptosi float %pos_y to i32
  %cx = lshr i32 %xi, 3
  %cy = lshr i32 %yi, 3
  %c = xor i32 %cx, %cy
  %odd = and i32 %c, 1
  %flip = icmp ne i32 %odd, 0
  %nr = fsub float 1.0, %r
  %ng = fsub float 1.0, %g
  %nb = fsub float 1.0, %b
  %or = select i1 %flip, float %nr, float %r
  %og = select i1 %flip, float %ng, float %g
  %ob = select i1 %flip, float %nb, float %b
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %or, float %og, float %ob, float 1.0, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="802" }

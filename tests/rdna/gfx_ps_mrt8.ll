; Pixel shader with eight colour targets (graphics pipeline, v0.14): param0 (colour c = r, g, b, a) interpolated
; with perspective at the pixel centre; mrtk = the channels of c turned by k mod 4 places (mrt1 = g, b, a, r),
; complemented (1 - x) for k >= 4.
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center) #0 {
  %i = extractelement <2 x float> %persp_center, i32 0
  %j = extractelement <2 x float> %persp_center, i32 1
  %q0 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 0, i32 %prim)
  %col0 = call float @llvm.amdgcn.interp.p2(float %q0, float %j, i32 0, i32 0, i32 %prim)
  %inv0 = fsub float 1.0, %col0
  %q1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 0, i32 %prim)
  %col1 = call float @llvm.amdgcn.interp.p2(float %q1, float %j, i32 1, i32 0, i32 %prim)
  %inv1 = fsub float 1.0, %col1
  %q2 = call float @llvm.amdgcn.interp.p1(float %i, i32 2, i32 0, i32 %prim)
  %col2 = call float @llvm.amdgcn.interp.p2(float %q2, float %j, i32 2, i32 0, i32 %prim)
  %inv2 = fsub float 1.0, %col2
  %q3 = call float @llvm.amdgcn.interp.p1(float %i, i32 3, i32 0, i32 %prim)
  %col3 = call float @llvm.amdgcn.interp.p2(float %q3, float %j, i32 3, i32 0, i32 %prim)
  %inv3 = fsub float 1.0, %col3
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %col0, float %col1, float %col2, float %col3, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 1, i32 15, float %col1, float %col2, float %col3, float %col0, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 2, i32 15, float %col2, float %col3, float %col0, float %col1, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 3, i32 15, float %col3, float %col0, float %col1, float %col2, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 4, i32 15, float %inv0, float %inv1, float %inv2, float %inv3, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 5, i32 15, float %inv1, float %inv2, float %inv3, float %inv0, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 6, i32 15, float %inv2, float %inv3, float %inv0, float %inv1, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 7, i32 15, float %inv3, float %inv0, float %inv1, float %inv2, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="2" }

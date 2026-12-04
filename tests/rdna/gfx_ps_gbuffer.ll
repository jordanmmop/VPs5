; Pixel shader with several targets and its own depth (graphics pipeline, v0.14): a G-buffer. param0 (colour)
; and param1 (u, v, 0, 1) interpolated with perspective at the pixel centre; mrt0 = the colour, mrt1 = (u, v, 0, 1),
; mrt2 = (1 - r, 1 - g, 1 - b, a); mrtz = 1.5 u - 0.25, the depth written by the shader (tested after it), NaN
; where a < 0.75: from -0.25 to 1.25 and NaN, so that the pipeline clamps it to [0, 1] and turns NaN into 0. The
; NaN depends on the alpha, the same at the three vertices of the triangles that use it (so exact once
; interpolated): the reference and Vulkan agree on its pixels, which a threshold on u or v would not give.
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center) #0 {
  %i = extractelement <2 x float> %persp_center, i32 0
  %j = extractelement <2 x float> %persp_center, i32 1
  %r1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 0, i32 %prim)
  %r = call float @llvm.amdgcn.interp.p2(float %r1, float %j, i32 0, i32 0, i32 %prim)
  %g1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 0, i32 %prim)
  %g = call float @llvm.amdgcn.interp.p2(float %g1, float %j, i32 1, i32 0, i32 %prim)
  %b1 = call float @llvm.amdgcn.interp.p1(float %i, i32 2, i32 0, i32 %prim)
  %b = call float @llvm.amdgcn.interp.p2(float %b1, float %j, i32 2, i32 0, i32 %prim)
  %a1 = call float @llvm.amdgcn.interp.p1(float %i, i32 3, i32 0, i32 %prim)
  %a = call float @llvm.amdgcn.interp.p2(float %a1, float %j, i32 3, i32 0, i32 %prim)
  %u1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 1, i32 %prim)
  %u = call float @llvm.amdgcn.interp.p2(float %u1, float %j, i32 0, i32 1, i32 %prim)
  %v1 = call float @llvm.amdgcn.interp.p1(float %i, i32 1, i32 1, i32 %prim)
  %v = call float @llvm.amdgcn.interp.p2(float %v1, float %j, i32 1, i32 1, i32 %prim)
  %nr = fsub float 1.0, %r
  %ng = fsub float 1.0, %g
  %nb = fsub float 1.0, %b
  %h = fmul float %u, 1.5
  %d = fsub float %h, 0.25
  %low = fcmp olt float %a, 0.75
  %z = select i1 %low, float 0x7FF8000000000000, float %d
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %r, float %g, float %b, float %a, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 1, i32 15, float %u, float %v, float 0.0, float 1.0, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 2, i32 15, float %nr, float %ng, float %nb, float %a, i1 false, i1 true)
  call void @llvm.amdgcn.exp.f32(i32 8, i32 1, float %z, float undef, float undef, float undef, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="2" }

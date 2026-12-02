; Pixel shader with export (graphics pipeline, v0.12): measures the interpolation. The 32 bits of param1.x
; interpolated (perspective-correct) are exported as 4 bytes (channel k = byte k / 255): the image holds the
; exact float of each pixel (byte x float(1/255), converted like OUTF: the byte back).
declare float @llvm.amdgcn.interp.p1(float, i32, i32, i32)
declare float @llvm.amdgcn.interp.p2(float, float, i32, i32, i32)
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center) #0 {
  %i = extractelement <2 x float> %persp_center, i32 0
  %j = extractelement <2 x float> %persp_center, i32 1
  %u1 = call float @llvm.amdgcn.interp.p1(float %i, i32 0, i32 1, i32 %prim)
  %u = call float @llvm.amdgcn.interp.p2(float %u1, float %j, i32 0, i32 1, i32 %prim)
  %bits = bitcast float %u to i32
  %b0 = and i32 %bits, 255
  %s1 = lshr i32 %bits, 8
  %b1 = and i32 %s1, 255
  %s2 = lshr i32 %bits, 16
  %b2 = and i32 %s2, 255
  %b3 = lshr i32 %bits, 24
  %f0 = uitofp i32 %b0 to float
  %f1 = uitofp i32 %b1 to float
  %f2 = uitofp i32 %b2 to float
  %f3 = uitofp i32 %b3 to float
  %k0 = fmul float %f0, 0x3F70101020000000
  %k1 = fmul float %f1, 0x3F70101020000000
  %k2 = fmul float %f2, 0x3F70101020000000
  %k3 = fmul float %f3, 0x3F70101020000000
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %k0, float %k1, float %k2, float %k3, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="2" }

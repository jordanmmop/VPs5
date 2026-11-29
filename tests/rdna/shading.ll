; Float shading of the interpolated colour: products, sums, fused multiply-add, min / max, floor, fract,
; square root, conversions, absolute value and negation.
declare float @llvm.sqrt.f32(float)
declare float @llvm.floor.f32(float)
declare float @llvm.fma.f32(float, float, float)
declare float @llvm.minnum.f32(float, float)
declare float @llvm.maxnum.f32(float, float)
declare float @llvm.fabs.f32(float)
define amdgpu_ps <4 x float> @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 %x, i32 %y, i32 %tri, i32 %flat, float %r, float %g, float %b, float %a) #0 {
  %fx = uitofp i32 %x to float
  %fy = sitofp i32 %y to float
  %k = bitcast i32 %c0 to float
  %u = fmul float %fx, %k
  %v = fmul float %fy, %k
  %fu = call float @llvm.floor.f32(float %u)
  %fr = fsub float %u, %fu
  %d = fsub float %r, %g
  %ad = call float @llvm.fabs.f32(float %d)
  %s = call float @llvm.sqrt.f32(float %ad)
  %m = call float @llvm.fma.f32(float %b, float %v, float %fr)
  %lo = call float @llvm.minnum.f32(float %m, float 1.0)
  %hi = call float @llvm.maxnum.f32(float %lo, float 0.0)
  %n = fneg float %a
  %q = fmul float %n, %s
  %qq = fadd float %q, 1.0
  %i = fptosi float %v to i32
  %ib = and i32 %i, 1
  %fb = sitofp i32 %ib to float
  %r0 = insertelement <4 x float> undef, float %hi, i32 0
  %r1 = insertelement <4 x float> %r0, float %s, i32 1
  %r2 = insertelement <4 x float> %r1, float %qq, i32 2
  %r3 = insertelement <4 x float> %r2, float %fb, i32 3
  ret <4 x float> %r3
}
attributes #0 = { "InitialPSInputAddr"="65535" }

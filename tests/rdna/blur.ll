; Average of (2 c0 + 1)^2 texels around the pixel, clamped to the texture (uniform loops, c0 in an SGPR).
declare <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32, i32, i32, <8 x i32>, i32, i32)
define amdgpu_ps <4 x float> @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 %x, i32 %y, i32 %tri, i32 %flat, float %r, float %g, float %b, float %a) #0 {
entry:
  %w1 = sub i32 %c1, 1
  %h1 = sub i32 %c2, 1
  %neg = sub i32 0, %c0
  br label %oy
oy:
  %dy = phi i32 [%neg, %entry], [%dy1, %oyend]
  %acc = phi <4 x float> [zeroinitializer, %entry], [%acc2, %oyend]
  br label %ox
ox:
  %dx = phi i32 [%neg, %oy], [%dx1, %ox]
  %a1 = phi <4 x float> [%acc, %oy], [%a2, %ox]
  %sx = add i32 %x, %dx
  %sxp = call i32 @llvm.smax.i32(i32 %sx, i32 0)
  %sxc = call i32 @llvm.smin.i32(i32 %sxp, i32 %w1)
  %sy = add i32 %y, %dy
  %syp = call i32 @llvm.smax.i32(i32 %sy, i32 0)
  %syc = call i32 @llvm.smin.i32(i32 %syp, i32 %h1)
  %t = call <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32 15, i32 %sxc, i32 %syc, <8 x i32> %t1, i32 0, i32 0)
  %a2 = fadd <4 x float> %a1, %t
  %dx1 = add i32 %dx, 1
  %cx = icmp sgt i32 %dx1, %c0
  br i1 %cx, label %oyend, label %ox
oyend:
  %acc2 = phi <4 x float> [%a2, %ox]
  %dy1 = add i32 %dy, 1
  %cy = icmp sgt i32 %dy1, %c0
  br i1 %cy, label %done, label %oy
done:
  %side = shl i32 %c0, 1
  %side1 = add i32 %side, 1
  %cnt = mul i32 %side1, %side1
  %fc = uitofp i32 %cnt to float
  %inv = fdiv arcp afn float 1.0, %fc
  %iv = insertelement <4 x float> undef, float %inv, i32 0
  %sp = shufflevector <4 x float> %iv, <4 x float> undef, <4 x i32> zeroinitializer
  %res = fmul <4 x float> %acc2, %sp
  ret <4 x float> %res
}
declare i32 @llvm.smax.i32(i32, i32)
declare i32 @llvm.smin.i32(i32, i32)
attributes #0 = { "InitialPSInputAddr"="65535" }

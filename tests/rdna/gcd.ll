; Greatest common divisor of two texel values by subtraction: data-dependent loop with an if / else inside.
declare <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32, i32, i32, <8 x i32>, i32, i32)
define amdgpu_ps float @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 %x, i32 %y, i32 %tri, i32 %flat, float %r, float %g, float %b, float %a) #0 {
entry:
  %ta = call <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32 1, i32 %x, i32 %y, <8 x i32> %t0, i32 0, i32 0)
  %tb = call <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32 2, i32 %y, i32 %x, <8 x i32> %t1, i32 0, i32 0)
  %fa = extractelement <4 x float> %ta, i32 0
  %fb = extractelement <4 x float> %tb, i32 0   ; dmask 2: the G channel comes first
  %sa = fmul float %fa, 255.0
  %sb = fmul float %fb, 255.0
  %ia = fptoui float %sa to i32
  %ib = fptoui float %sb to i32
  %a0 = add i32 %ia, 1
  %b0 = add i32 %ib, 1
  br label %loop
loop:
  %ga = phi i32 [%a0, %entry], [%a1, %step]
  %gb = phi i32 [%b0, %entry], [%b1, %step]
  %n = phi i32 [0, %entry], [%n1, %step]
  %eq = icmp eq i32 %ga, %gb
  br i1 %eq, label %done, label %cmp
cmp:
  %lt = icmp ult i32 %ga, %gb
  br i1 %lt, label %bigger, label %smaller
bigger:
  %bb = sub i32 %gb, %ga
  br label %step
smaller:
  %aa = sub i32 %ga, %gb
  br label %step
step:
  %a1 = phi i32 [%ga, %bigger], [%aa, %smaller]
  %b1 = phi i32 [%bb, %bigger], [%gb, %smaller]
  %n1 = add i32 %n, 1
  br label %loop
done:
  %hi = shl i32 %n, 8
  %o = or i32 %ga, %hi
  %packed = bitcast i32 %o to float
  ret float %packed
}
attributes #0 = { "InitialPSInputAddr"="65535" }

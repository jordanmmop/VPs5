; Divergent if / else / select on integers, signed and unsigned comparisons, division by a constant.
define amdgpu_ps float @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 %x, i32 %y, i32 %tri, i32 %flat, float %r, float %g, float %b, float %a) #0 {
entry:
  %v = xor i32 %x, %y
  %bit = and i32 %v, 8
  %z = icmp eq i32 %bit, 0
  br i1 %z, label %then, label %else
then:
  %t = mul i32 %x, %c0
  %tl = lshr i32 %t, 3
  %tm = or i32 %tl, %flat
  br label %join
else:
  %e = udiv i32 %y, 3
  %e2 = shl i32 %e, %tri
  %e3 = sub i32 %c1, %e2
  %sh = ashr i32 %e3, 2
  br label %join
join:
  %res = phi i32 [%tm, %then], [%sh, %else]
  %s = icmp sgt i32 %res, %c2
  %res2 = select i1 %s, i32 %res, i32 %c3
  %u = icmp ult i32 %x, %c4
  %k = add i32 %res2, 77
  %res3 = select i1 %u, i32 %k, i32 %res2
  %packed = bitcast i32 %res3 to float
  ret float %packed
}
attributes #0 = { "InitialPSInputAddr"="65535" }

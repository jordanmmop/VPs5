; Integer pattern: ((x * c0) ^ (y * c1)) >> 3, masked, mixed with the triangle and the flat colour.
define amdgpu_ps float @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 %x, i32 %y, i32 %tri, i32 %flat, float %r, float %g, float %b, float %a) #0 {
  %px = mul i32 %x, %c0
  %py = mul i32 %y, %c1
  %v = xor i32 %px, %py
  %s = lshr i32 %v, 3
  %m = and i32 %s, %c2
  %t = shl i32 %tri, 20
  %w = xor i32 %m, %t
  %o = xor i32 %w, %flat
  %packed = bitcast i32 %o to float
  ret float %packed
}
attributes #0 = { "InitialPSInputAddr"="65535" }

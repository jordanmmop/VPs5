; Integer Mandelbrot (12 fractional bits), divergent loop with early exit; colour from the count.
define amdgpu_ps float @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 %x, i32 %y, i32 %tri, i32 %flat, float %r, float %g, float %b, float %a) #0 {
entry:
  %cx = mul i32 %x, %c0
  %cr = add i32 %cx, %c1
  %cy = mul i32 %y, %c2
  %ci = add i32 %cy, %c3
  br label %loop
loop:
  %zr = phi i32 [0, %entry], [%nzr, %body]
  %zi = phi i32 [0, %entry], [%nzi, %body]
  %n = phi i32 [0, %entry], [%n1, %body]
  %zr2m = mul i32 %zr, %zr
  %zr2 = ashr i32 %zr2m, 12
  %zi2m = mul i32 %zi, %zi
  %zi2 = ashr i32 %zi2m, 12
  %m = add i32 %zr2, %zi2
  %out = icmp sgt i32 %m, 16384
  %lim = icmp uge i32 %n, %c4
  %stop = or i1 %out, %lim
  br i1 %stop, label %done, label %body
body:
  %d = sub i32 %zr2, %zi2
  %nzr = add i32 %d, %cr
  %p = mul i32 %zr, %zi
  %p2 = ashr i32 %p, 11
  %nzi = add i32 %p2, %ci
  %n1 = add i32 %n, 1
  br label %loop
done:
  %col = mul i32 %n, 197379
  %o = or i32 %col, -16777216
  %packed = bitcast i32 %o to float
  ret float %packed
}
attributes #0 = { "InitialPSInputAddr"="65535" }

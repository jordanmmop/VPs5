; Float Mandelbrot, divergent loop; colour read in a palette texture (image_load).
declare <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32, i32, i32, <8 x i32>, i32, i32)
define amdgpu_ps <4 x float> @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 %x, i32 %y, i32 %tri, i32 %flat, float %r, float %g, float %b, float %a) #0 {
entry:
  %fx = uitofp i32 %x to float
  %fy = uitofp i32 %y to float
  %sx = bitcast i32 %c0 to float
  %ox = bitcast i32 %c1 to float
  %sy = bitcast i32 %c2 to float
  %oy = bitcast i32 %c3 to float
  %cr0 = fmul float %fx, %sx
  %cr = fadd float %cr0, %ox
  %ci0 = fmul float %fy, %sy
  %ci = fadd float %ci0, %oy
  br label %loop
loop:
  %zr = phi float [0.0, %entry], [%nzr, %body]
  %zi = phi float [0.0, %entry], [%nzi, %body]
  %n = phi i32 [0, %entry], [%n1, %body]
  %zr2 = fmul float %zr, %zr
  %zi2 = fmul float %zi, %zi
  %m = fadd float %zr2, %zi2
  %out = fcmp ogt float %m, 4.0
  %lim = icmp uge i32 %n, %c4
  %stop = or i1 %out, %lim
  br i1 %stop, label %done, label %body
body:
  %d = fsub float %zr2, %zi2
  %nzr = fadd float %d, %cr
  %p = fmul float %zr, %zi
  %p2 = fadd float %p, %p
  %nzi = fadd float %p2, %ci
  %n1 = add i32 %n, 1
  br label %loop
done:
  %idx = and i32 %n, 15
  %c = call <4 x float> @llvm.amdgcn.image.load.2d.v4f32.i32(i32 15, i32 %idx, i32 0, <8 x i32> %t0, i32 0, i32 0)
  ret <4 x float> %c
}
attributes #0 = { "InitialPSInputAddr"="65535" }

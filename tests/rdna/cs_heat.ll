; groupe : 64 x 1 x 1
; Compute shader (groups of 64 threads = 2 waves), floats: one explicit step of the heat equation on the
; N floats of buffer 0 (N = word 0 of buffer 3, k = word 1 as a float): u'[i] = fma(k, u[i-1] - 2 u[i] +
; u[i+1], u[i]), the ends kept fixed. The group loads its 64 values and the two neighbours into an LDS tile.
@tile = internal addrspace(3) global [66 x float] undef, align 4
declare float @llvm.amdgcn.raw.buffer.load.f32(<4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.raw.buffer.store.f32(float, <4 x i32>, i32, i32, i32)
declare i32 @llvm.amdgcn.s.buffer.load.i32(<4 x i32>, i32, i32)
declare void @llvm.amdgcn.s.barrier()
declare float @llvm.fma.f32(float, float, float)
declare i32 @llvm.umin.i32(i32, i32)
define amdgpu_cs void @main(<4 x i32> inreg %b0, <4 x i32> inreg %b1, <4 x i32> inreg %b2, <4 x i32> inreg %b3, i32 inreg %gx, i32 inreg %gy, i32 inreg %gz, i32 %lx, i32 %ly, i32 %lz) #0 {
entry:
  %n = call i32 @llvm.amdgcn.s.buffer.load.i32(<4 x i32> %b3, i32 0, i32 0)
  %kb = call i32 @llvm.amdgcn.s.buffer.load.i32(<4 x i32> %b3, i32 4, i32 0)
  %k = bitcast i32 %kb to float
  %base = shl i32 %gx, 6
  %i = add i32 %base, %lx
  %last = sub i32 %n, 1
  %off = shl i32 %i, 2
  %u = call float @llvm.amdgcn.raw.buffer.load.f32(<4 x i32> %b0, i32 %off, i32 0, i32 0)
  %t1 = add i32 %lx, 1
  %pt = getelementptr [66 x float], ptr addrspace(3) @tile, i32 0, i32 %t1
  store float %u, ptr addrspace(3) %pt
  %first = icmp eq i32 %lx, 0
  br i1 %first, label %left, label %l2
left:
  %ilm = sub i32 %i, 1
  %isz = icmp eq i32 %i, 0
  %il = select i1 %isz, i32 0, i32 %ilm
  %ol = shl i32 %il, 2
  %ul = call float @llvm.amdgcn.raw.buffer.load.f32(<4 x i32> %b0, i32 %ol, i32 0, i32 0)
  store float %ul, ptr addrspace(3) @tile
  br label %l2
l2:
  %lastl = icmp eq i32 %lx, 63
  br i1 %lastl, label %right, label %sync
right:
  %irp = add i32 %i, 1
  %ir = call i32 @llvm.umin.i32(i32 %irp, i32 %last)
  %orr = shl i32 %ir, 2
  %ur = call float @llvm.amdgcn.raw.buffer.load.f32(<4 x i32> %b0, i32 %orr, i32 0, i32 0)
  %pr = getelementptr [66 x float], ptr addrspace(3) @tile, i32 0, i32 65
  store float %ur, ptr addrspace(3) %pr
  br label %sync
sync:
  call void @llvm.amdgcn.s.barrier()
  %pl = getelementptr [66 x float], ptr addrspace(3) @tile, i32 0, i32 %lx
  %t2 = add i32 %lx, 2
  %pn = getelementptr [66 x float], ptr addrspace(3) @tile, i32 0, i32 %t2
  %a = load float, ptr addrspace(3) %pl
  %c = load float, ptr addrspace(3) %pn
  %u2 = fmul float %u, 2.0
  %ac = fadd float %a, %c
  %lap = fsub float %ac, %u2
  %r = call float @llvm.fma.f32(float %k, float %lap, float %u)
  %edge0 = icmp eq i32 %i, 0
  %edge1 = icmp uge i32 %i, %last
  %edge = or i1 %edge0, %edge1
  %res = select i1 %edge, float %u, float %r
  call void @llvm.amdgcn.raw.buffer.store.f32(float %res, <4 x i32> %b1, i32 %off, i32 0, i32 0)
  ret void
}
attributes #0 = { "amdgpu-flat-work-group-size"="64,64" "denormal-fp-math-f32"="preserve-sign,preserve-sign" }

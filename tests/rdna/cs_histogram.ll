; groupe : 256 x 1 x 1
; Compute shader (groups of 256 threads = 8 waves): histogram of the bytes of buffer 0. Each group counts
; its 256 words (1024 bytes) in 256 LDS bins with LDS atomics, then adds its bins to buffer 1 with buffer
; atomics. The result does not depend on the order of the atomics.
@bins = internal addrspace(3) global [256 x i32] undef, align 4
declare i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32>, i32, i32, i32)
declare i32 @llvm.amdgcn.raw.buffer.atomic.add.i32(i32, <4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.s.barrier()
define amdgpu_cs void @main(<4 x i32> inreg %b0, <4 x i32> inreg %b1, <4 x i32> inreg %b2, <4 x i32> inreg %b3, i32 inreg %gx, i32 inreg %gy, i32 inreg %gz, i32 %lx, i32 %ly, i32 %lz) #0 {
entry:
  %pb = getelementptr [256 x i32], ptr addrspace(3) @bins, i32 0, i32 %lx
  store i32 0, ptr addrspace(3) %pb
  call void @llvm.amdgcn.s.barrier()
  %base = shl i32 %gx, 8
  %i = add i32 %base, %lx
  %off = shl i32 %i, 2
  %v = call i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32> %b0, i32 %off, i32 0, i32 0)
  %c0 = and i32 %v, 255
  %s1 = lshr i32 %v, 8
  %c1 = and i32 %s1, 255
  %s2 = lshr i32 %v, 16
  %c2 = and i32 %s2, 255
  %c3 = lshr i32 %v, 24
  %q0 = getelementptr [256 x i32], ptr addrspace(3) @bins, i32 0, i32 %c0
  %q1 = getelementptr [256 x i32], ptr addrspace(3) @bins, i32 0, i32 %c1
  %q2 = getelementptr [256 x i32], ptr addrspace(3) @bins, i32 0, i32 %c2
  %q3 = getelementptr [256 x i32], ptr addrspace(3) @bins, i32 0, i32 %c3
  %a0 = atomicrmw add ptr addrspace(3) %q0, i32 1 monotonic
  %a1 = atomicrmw add ptr addrspace(3) %q1, i32 1 monotonic
  %a2 = atomicrmw add ptr addrspace(3) %q2, i32 1 monotonic
  %a3 = atomicrmw add ptr addrspace(3) %q3, i32 1 monotonic
  call void @llvm.amdgcn.s.barrier()
  %n = load i32, ptr addrspace(3) %pb
  %nz = icmp ne i32 %n, 0
  br i1 %nz, label %add, label %ret
add:
  %ho = shl i32 %lx, 2
  %old = call i32 @llvm.amdgcn.raw.buffer.atomic.add.i32(i32 %n, <4 x i32> %b1, i32 %ho, i32 0, i32 0)
  br label %ret
ret:
  ret void
}
attributes #0 = { "amdgpu-flat-work-group-size"="256,256" }

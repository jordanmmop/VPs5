; groupe : 64 x 1 x 1
; Compute shader (groups of 64 threads = 2 waves): sum of the 64 words of each group of buffer 0, multiplied
; by k (word 0 of buffer 3, scalar load), reduced in the LDS by halves with a barrier between the steps.
; Word g of buffer 1 = result of group g.
@lds = internal addrspace(3) global [64 x i32] undef, align 4
declare i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.raw.buffer.store.i32(i32, <4 x i32>, i32, i32, i32)
declare i32 @llvm.amdgcn.s.buffer.load.i32(<4 x i32>, i32, i32)
declare void @llvm.amdgcn.s.barrier()
define amdgpu_cs void @main(<4 x i32> inreg %b0, <4 x i32> inreg %b1, <4 x i32> inreg %b2, <4 x i32> inreg %b3, i32 inreg %gx, i32 inreg %gy, i32 inreg %gz, i32 %lx, i32 %ly, i32 %lz) #0 {
entry:
  %k = call i32 @llvm.amdgcn.s.buffer.load.i32(<4 x i32> %b3, i32 0, i32 0)
  %base = shl i32 %gx, 6
  %i = add i32 %base, %lx
  %off = shl i32 %i, 2
  %v = call i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32> %b0, i32 %off, i32 0, i32 0)
  %vk = mul i32 %v, %k
  %p = getelementptr [64 x i32], ptr addrspace(3) @lds, i32 0, i32 %lx
  store i32 %vk, ptr addrspace(3) %p
  call void @llvm.amdgcn.s.barrier()
  br label %loop
loop:
  %s = phi i32 [32, %entry], [%s2, %next]
  %c = icmp ult i32 %lx, %s
  br i1 %c, label %add, label %next
add:
  %j = add i32 %lx, %s
  %q = getelementptr [64 x i32], ptr addrspace(3) @lds, i32 0, i32 %j
  %a = load i32, ptr addrspace(3) %p
  %b = load i32, ptr addrspace(3) %q
  %ab = add i32 %a, %b
  store i32 %ab, ptr addrspace(3) %p
  br label %next
next:
  call void @llvm.amdgcn.s.barrier()
  %s2 = lshr i32 %s, 1
  %done = icmp eq i32 %s2, 0
  br i1 %done, label %end, label %loop
end:
  %z = icmp eq i32 %lx, 0
  br i1 %z, label %w, label %ret
w:
  %r = load i32, ptr addrspace(3) @lds
  %o = shl i32 %gx, 2
  call void @llvm.amdgcn.raw.buffer.store.i32(i32 %r, <4 x i32> %b1, i32 %o, i32 0, i32 0)
  br label %ret
ret:
  ret void
}
attributes #0 = { "amdgpu-flat-work-group-size"="64,64" }

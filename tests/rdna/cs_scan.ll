; groupe : 128 x 1 x 1
; Compute shader (groups of 128 threads = 4 waves): inclusive prefix sum of the 128 words of each group of
; buffer 0 into buffer 1 (Hillis-Steele, two LDS arrays swapped at each of the 7 steps, barrier after each).
@lds = internal addrspace(3) global [256 x i32] undef, align 4
declare i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.raw.buffer.store.i32(i32, <4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.s.barrier()
define amdgpu_cs void @main(<4 x i32> inreg %b0, <4 x i32> inreg %b1, <4 x i32> inreg %b2, <4 x i32> inreg %b3, i32 inreg %gx, i32 inreg %gy, i32 inreg %gz, i32 %lx, i32 %ly, i32 %lz) #0 {
entry:
  %base = shl i32 %gx, 7
  %i = add i32 %base, %lx
  %off = shl i32 %i, 2
  %v = call i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32> %b0, i32 %off, i32 0, i32 0)
  %p0 = getelementptr [256 x i32], ptr addrspace(3) @lds, i32 0, i32 %lx
  store i32 %v, ptr addrspace(3) %p0
  call void @llvm.amdgcn.s.barrier()
  br label %loop
loop:
  %d = phi i32 [1, %entry], [%d2, %loop]
  %cur = phi i32 [0, %entry], [%nxt, %loop]
  %nxt = xor i32 %cur, 128
  %ic = add i32 %cur, %lx
  %pc = getelementptr [256 x i32], ptr addrspace(3) @lds, i32 0, i32 %ic
  %x = load i32, ptr addrspace(3) %pc
  %ge = icmp uge i32 %lx, %d
  %lo = sub i32 %lx, %d
  %il = add i32 %cur, %lo
  %ilc = select i1 %ge, i32 %il, i32 %ic
  %pl = getelementptr [256 x i32], ptr addrspace(3) @lds, i32 0, i32 %ilc
  %y = load i32, ptr addrspace(3) %pl
  %yz = select i1 %ge, i32 %y, i32 0
  %s = add i32 %x, %yz
  %in = add i32 %nxt, %lx
  %pn = getelementptr [256 x i32], ptr addrspace(3) @lds, i32 0, i32 %in
  store i32 %s, ptr addrspace(3) %pn
  call void @llvm.amdgcn.s.barrier()
  %d2 = shl i32 %d, 1
  %more = icmp ult i32 %d2, 128
  br i1 %more, label %loop, label %end
end:
  %ir = add i32 %nxt, %lx
  %pr = getelementptr [256 x i32], ptr addrspace(3) @lds, i32 0, i32 %ir
  %r = load i32, ptr addrspace(3) %pr
  call void @llvm.amdgcn.raw.buffer.store.i32(i32 %r, <4 x i32> %b1, i32 %off, i32 0, i32 0)
  ret void
}
attributes #0 = { "amdgpu-flat-work-group-size"="128,128" }

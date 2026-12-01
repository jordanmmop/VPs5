; groupe : 8 x 8 x 1
; Compute shader (groups of 8 x 8 threads, two-dimensional): transposes the W x H matrix of words of
; buffer 0 (W = word 0, H = word 1 of buffer 3) into buffer 1 (H x W) through an 8 x 9 tile in the LDS.
@tile = internal addrspace(3) global [72 x i32] undef, align 4
declare i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.raw.buffer.store.i32(i32, <4 x i32>, i32, i32, i32)
declare i32 @llvm.amdgcn.s.buffer.load.i32(<4 x i32>, i32, i32)
declare void @llvm.amdgcn.s.barrier()
define amdgpu_cs void @main(<4 x i32> inreg %b0, <4 x i32> inreg %b1, <4 x i32> inreg %b2, <4 x i32> inreg %b3, i32 inreg %gx, i32 inreg %gy, i32 inreg %gz, i32 %lx, i32 %ly, i32 %lz) #0 {
entry:
  %w = call i32 @llvm.amdgcn.s.buffer.load.i32(<4 x i32> %b3, i32 0, i32 0)
  %h = call i32 @llvm.amdgcn.s.buffer.load.i32(<4 x i32> %b3, i32 4, i32 0)
  %x0 = shl i32 %gx, 3
  %y0 = shl i32 %gy, 3
  %x = add i32 %x0, %lx
  %y = add i32 %y0, %ly
  %row = mul i32 %y, %w
  %idx = add i32 %row, %x
  %off = shl i32 %idx, 2
  %v = call i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32> %b0, i32 %off, i32 0, i32 0)
  %t9 = mul i32 %ly, 9
  %ti = add i32 %t9, %lx
  %pt = getelementptr [72 x i32], ptr addrspace(3) @tile, i32 0, i32 %ti
  store i32 %v, ptr addrspace(3) %pt
  call void @llvm.amdgcn.s.barrier()
  %u9 = mul i32 %lx, 9
  %ui = add i32 %u9, %ly
  %pu = getelementptr [72 x i32], ptr addrspace(3) @tile, i32 0, i32 %ui
  %r = load i32, ptr addrspace(3) %pu
  %ox = add i32 %y0, %lx
  %oy = add i32 %x0, %ly
  %orow = mul i32 %oy, %h
  %oidx = add i32 %orow, %ox
  %ooff = shl i32 %oidx, 2
  call void @llvm.amdgcn.raw.buffer.store.i32(i32 %r, <4 x i32> %b1, i32 %ooff, i32 0, i32 0)
  ret void
}
attributes #0 = { "amdgpu-flat-work-group-size"="64,64" }

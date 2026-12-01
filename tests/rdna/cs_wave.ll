; groupe : 32 x 1 x 1
; Compute shader (groups of 32 threads = 1 wave): operations between the lanes of a wave on the word v of
; each lane (buffer 0). Buffer 1 receives 4 words per lane: the inclusive prefix sum of the wave (DPP row_shr
; within the rows of 16 lanes, then lane 15 read by v_readlane for the second row), the rank of the lane
; among the odd values (ballot, v_mbcnt) with their count, the value of lane l ^ 16 (ds_swizzle) plus lane
; 31 - l (ds_bpermute), and lane l of the other row (v_permlanex16) xor the row mirror (DPP) xor the first
; lane's value (v_readfirstlane), with the wave total written in lane 5 (v_writelane). Buffer 2: the odd
; values packed by rank.
declare i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.raw.buffer.store.v4i32(<4 x i32>, <4 x i32>, i32, i32, i32)
declare void @llvm.amdgcn.raw.buffer.store.i32(i32, <4 x i32>, i32, i32, i32)
declare i32 @llvm.amdgcn.update.dpp.i32(i32, i32, i32, i32, i32, i1)
declare i32 @llvm.amdgcn.readlane(i32, i32)
declare i32 @llvm.amdgcn.readfirstlane(i32)
declare i32 @llvm.amdgcn.writelane(i32, i32, i32)
declare i32 @llvm.amdgcn.ballot.i32(i1)
declare i32 @llvm.amdgcn.mbcnt.lo(i32, i32)
declare i32 @llvm.amdgcn.permlanex16(i32, i32, i32, i32, i1, i1)
declare i32 @llvm.amdgcn.ds.swizzle(i32, i32)
declare i32 @llvm.amdgcn.ds.bpermute(i32, i32)
declare i32 @llvm.ctpop.i32(i32)
define amdgpu_cs void @main(<4 x i32> inreg %b0, <4 x i32> inreg %b1, <4 x i32> inreg %b2, <4 x i32> inreg %b3, i32 inreg %gx, i32 inreg %gy, i32 inreg %gz, i32 %lx, i32 %ly, i32 %lz) #0 {
entry:
  %base = shl i32 %gx, 5
  %i = add i32 %base, %lx
  %off = shl i32 %i, 2
  %v = call i32 @llvm.amdgcn.raw.buffer.load.i32(<4 x i32> %b0, i32 %off, i32 0, i32 0)
  %d1 = call i32 @llvm.amdgcn.update.dpp.i32(i32 0, i32 %v, i32 273, i32 15, i32 15, i1 true)
  %s1 = add i32 %v, %d1
  %d2 = call i32 @llvm.amdgcn.update.dpp.i32(i32 0, i32 %s1, i32 274, i32 15, i32 15, i1 true)
  %s2 = add i32 %s1, %d2
  %d3 = call i32 @llvm.amdgcn.update.dpp.i32(i32 0, i32 %s2, i32 276, i32 15, i32 15, i1 true)
  %s3 = add i32 %s2, %d3
  %d4 = call i32 @llvm.amdgcn.update.dpp.i32(i32 0, i32 %s3, i32 280, i32 15, i32 15, i1 true)
  %s4 = add i32 %s3, %d4
  %r15 = call i32 @llvm.amdgcn.readlane(i32 %s4, i32 15)
  %hi = icmp uge i32 %lx, 16
  %add = select i1 %hi, i32 %r15, i32 0
  %scan = add i32 %s4, %add
  %total = call i32 @llvm.amdgcn.readlane(i32 %scan, i32 31)
  %odd = and i32 %v, 1
  %isodd = icmp ne i32 %odd, 0
  %mask = call i32 @llvm.amdgcn.ballot.i32(i1 %isodd)
  %rank = call i32 @llvm.amdgcn.mbcnt.lo(i32 %mask, i32 0)
  %count = call i32 @llvm.ctpop.i32(i32 %mask)
  %cnt16 = shl i32 %count, 16
  %rc = or i32 %rank, %cnt16
  %swz = call i32 @llvm.amdgcn.ds.swizzle(i32 %v, i32 16415)
  %rl = sub i32 31, %lx
  %ra = shl i32 %rl, 2
  %rev = call i32 @llvm.amdgcn.ds.bpermute(i32 %ra, i32 %v)
  %sr = add i32 %swz, %rev
  %px = call i32 @llvm.amdgcn.permlanex16(i32 0, i32 %v, i32 1985229328, i32 -19088744, i1 false, i1 false)
  %mir = call i32 @llvm.amdgcn.update.dpp.i32(i32 0, i32 %v, i32 320, i32 15, i32 15, i1 false)
  %first = call i32 @llvm.amdgcn.readfirstlane(i32 %v)
  %x1 = xor i32 %px, %mir
  %x2 = xor i32 %x1, %first
  %wl = call i32 @llvm.amdgcn.writelane(i32 %total, i32 5, i32 %x2)
  %o0 = insertelement <4 x i32> undef, i32 %scan, i32 0
  %o1 = insertelement <4 x i32> %o0, i32 %rc, i32 1
  %o2 = insertelement <4 x i32> %o1, i32 %sr, i32 2
  %o3 = insertelement <4 x i32> %o2, i32 %wl, i32 3
  %off4 = shl i32 %i, 4
  call void @llvm.amdgcn.raw.buffer.store.v4i32(<4 x i32> %o3, <4 x i32> %b1, i32 %off4, i32 0, i32 0)
  br i1 %isodd, label %pack, label %ret
pack:
  %pi = add i32 %base, %rank
  %po = shl i32 %pi, 2
  call void @llvm.amdgcn.raw.buffer.store.i32(i32 %v, <4 x i32> %b2, i32 %po, i32 0, i32 0)
  br label %ret
ret:
  ret void
}
attributes #0 = { "amdgpu-flat-work-group-size"="32,32" }

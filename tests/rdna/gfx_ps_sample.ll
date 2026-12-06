; Pixel shader with export (v0.15): image_sample (LOD from the quad: s_wqm_b32) of texture 0 with the sampler of
; slot 0 (words 4 to 7 of its descriptor) at coordinates computed from the pixel centre (POS_X_FLOAT, POS_Y_FLOAT,
; exact in both renderers): s = x * c0 + c1, t = y * c2 + c3 (constants read as floats, fmul then fadd).
; mrt0 = the texel as sampled: the difference with Vulkan is the sampler's alone.
declare void @llvm.amdgcn.exp.f32(i32, i32, float, float, float, float, i1, i1)
declare <4 x float> @llvm.amdgcn.image.sample.2d.v4f32.f32(i32, float, float, <8 x i32>, <4 x i32>, i1, i32, i32)
define amdgpu_ps void @main(<8 x i32> inreg %t0, <8 x i32> inreg %t1, <8 x i32> inreg %t2, <8 x i32> inreg %t3, i32 inreg %c0, i32 inreg %c1, i32 inreg %c2, i32 inreg %c3, i32 inreg %c4, i32 inreg %c5, i32 inreg %c6, i32 inreg %c7, i32 inreg %prim, <2 x float> %persp_sample, <2 x float> %persp_center, <2 x float> %persp_centroid, <3 x float> %persp_pull, <2 x float> %linear_sample, <2 x float> %linear_center, <2 x float> %linear_centroid, float %line_stipple, float %pos_x, float %pos_y) #0 {
  %k0 = bitcast i32 %c0 to float
  %k1 = bitcast i32 %c1 to float
  %k2 = bitcast i32 %c2 to float
  %k3 = bitcast i32 %c3 to float
  %xs = fmul float %pos_x, %k0
  %s = fadd float %xs, %k1
  %ys = fmul float %pos_y, %k2
  %t = fadd float %ys, %k3
  %smp = shufflevector <8 x i32> %t0, <8 x i32> poison, <4 x i32> <i32 4, i32 5, i32 6, i32 7>
  %tex = call <4 x float> @llvm.amdgcn.image.sample.2d.v4f32.f32(i32 15, float %s, float %t, <8 x i32> %t0, <4 x i32> %smp, i1 false, i32 0, i32 0)
  %r = extractelement <4 x float> %tex, i32 0
  %g = extractelement <4 x float> %tex, i32 1
  %b = extractelement <4 x float> %tex, i32 2
  %a = extractelement <4 x float> %tex, i32 3
  call void @llvm.amdgcn.exp.f32(i32 0, i32 15, float %r, float %g, float %b, float %a, i1 true, i1 true)
  ret void
}
attributes #0 = { "InitialPSInputAddr"="0x0322" }

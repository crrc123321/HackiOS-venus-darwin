; SPDX-License-Identifier: LicenseRef-MITNC-1.1
; Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
;
; ycbcr_p010_fs: fragment shader converting separate luma (t0: R16Unorm or R8Unorm) and
; interleaved chroma (t1: RG16Unorm or RG8Unorm) planes of a biplanar YCbCr IOSurface
; ('x420'/'xf20' 10-bit P010 or generic 2-plane) to RGB via a 3x4 affine constant matrix.

source_filename = "ycbcr_p010_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @ycbcr_p010_fs(<4 x float> %uv4, ptr addrspace(2) %m, ptr addrspace(1) %t0, ptr addrspace(1) %t1, ptr addrspace(2) %s) local_unnamed_addr {
  %uv = shufflevector <4 x float> %uv4, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %sr0 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t0, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %sr1 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t1, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %yv  = extractvalue { <4 x float>, i8 } %sr0, 0
  %cv  = extractvalue { <4 x float>, i8 } %sr1, 0
  %y   = extractelement <4 x float> %yv, i32 0
  %cb  = extractelement <4 x float> %cv, i32 0
  %cr  = extractelement <4 x float> %cv, i32 1

  %m0 = load <4 x float>, ptr addrspace(2) %m, align 16
  %p1 = getelementptr inbounds <4 x float>, ptr addrspace(2) %m, i64 1
  %m1 = load <4 x float>, ptr addrspace(2) %p1, align 16
  %p2 = getelementptr inbounds <4 x float>, ptr addrspace(2) %m, i64 2
  %m2 = load <4 x float>, ptr addrspace(2) %p2, align 16

  %r_x = extractelement <4 x float> %m0, i32 0
  %r_y = extractelement <4 x float> %m0, i32 1
  %r_z = extractelement <4 x float> %m0, i32 2
  %r_w = extractelement <4 x float> %m0, i32 3
  %r0 = fmul float %y, %r_x
  %r1 = fmul float %cb, %r_y
  %r2 = fmul float %cr, %r_z
  %r3 = fadd float %r0, %r1
  %r4 = fadd float %r3, %r2
  %r5 = fadd float %r4, %r_w
  %r_lo = fcmp olt float %r5, 0.000000e+00
  %r_c0 = select i1 %r_lo, float 0.000000e+00, float %r5
  %r_hi = fcmp ogt float %r_c0, 1.000000e+00
  %r_ok = select i1 %r_hi, float 1.000000e+00, float %r_c0

  %g_x = extractelement <4 x float> %m1, i32 0
  %g_y = extractelement <4 x float> %m1, i32 1
  %g_z = extractelement <4 x float> %m1, i32 2
  %g_w = extractelement <4 x float> %m1, i32 3
  %g0 = fmul float %y, %g_x
  %g1 = fmul float %cb, %g_y
  %g2 = fmul float %cr, %g_z
  %g3 = fadd float %g0, %g1
  %g4 = fadd float %g3, %g2
  %g5 = fadd float %g4, %g_w
  %g_lo = fcmp olt float %g5, 0.000000e+00
  %g_c0 = select i1 %g_lo, float 0.000000e+00, float %g5
  %g_hi = fcmp ogt float %g_c0, 1.000000e+00
  %g_ok = select i1 %g_hi, float 1.000000e+00, float %g_c0

  %b_x = extractelement <4 x float> %m2, i32 0
  %b_y = extractelement <4 x float> %m2, i32 1
  %b_z = extractelement <4 x float> %m2, i32 2
  %b_w = extractelement <4 x float> %m2, i32 3
  %b0 = fmul float %y, %b_x
  %b1 = fmul float %cb, %b_y
  %b2 = fmul float %cr, %b_z
  %b3 = fadd float %b0, %b1
  %b4 = fadd float %b3, %b2
  %b5 = fadd float %b4, %b_w
  %b_lo = fcmp olt float %b5, 0.000000e+00
  %b_c0 = select i1 %b_lo, float 0.000000e+00, float %b5
  %b_hi = fcmp ogt float %b_c0, 1.000000e+00
  %b_ok = select i1 %b_hi, float 1.000000e+00, float %b_c0

  %o0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %r_ok, i32 0
  %o1 = insertelement <4 x float> %o0, float %g_ok, i32 1
  %o2 = insertelement <4 x float> %o1, float %b_ok, i32 2
  ret <4 x float> %o2
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @ycbcr_p010_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8, !9, !10}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 48, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 48, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"m"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t0"}
!9 = !{i32 3, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t1"}
!10 = !{i32 4, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}

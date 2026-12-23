; SPDX-License-Identifier: MIT
; Copyright (c) 2026 the HakiOS authors (Scion).
;
; M3b depth-texture sample test (gl1041), hand-written as AIR like
; hk_texsample_frag.ll and tools/metal/air/tri_shadow_fs.ll:
;
;     fragment float4 hk_depth_frag(float4 pos [[position]],
;                                   depth2d<float> t [[texture(0)]],
;                                   sampler s [[sampler(0)]]) {
;         float d = t.sample(s, pos.xy / 8.0);   // pixel's own depth texel
;         return float4(d, d, d, 1.0);
;     }

source_filename = "hk_depth_frag"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

%struct._texture_2d_t = type opaque
%struct._sampler_t = type opaque

define <{ <4 x float> }> @hk_depth_frag(<4 x float> %pos, %struct._texture_2d_t addrspace(1)* %t, %struct._sampler_t addrspace(2)* %s) local_unnamed_addr {
  %xy = shufflevector <4 x float> %pos, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %uv = fmul <2 x float> %xy, <float 1.250000e-01, float 1.250000e-01>
  %r = tail call { float, i8 } @air.sample_depth_2d.f32(%struct._texture_2d_t addrspace(1)* %t, %struct._sampler_t addrspace(2)* %s, i32 1, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { float, i8 } %r, 0
  %d0 = insertelement <4 x float> <float poison, float poison, float poison, float poison>, float %v, i32 0
  %d1 = insertelement <4 x float> %d0, float %v, i32 1
  %d2 = insertelement <4 x float> %d1, float %v, i32 2
  %d3 = insertelement <4 x float> %d2, float 1.000000e+00, i32 3
  %o = insertvalue <{ <4 x float> }> undef, <4 x float> %d3, 0
  ret <{ <4 x float> }> %o
}

declare { float, i8 } @air.sample_depth_2d.f32(%struct._texture_2d_t addrspace(1)*, %struct._sampler_t addrspace(2)*, i32, <2 x float>, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr

!air.fragment = !{!0}
!air.version = !{!8}
!air.language_version = !{!9}

!0 = !{<{ <4 x float> }> (<4 x float>, %struct._texture_2d_t addrspace(1)*, %struct._sampler_t addrspace(2)*)* @hk_depth_frag, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!3 = !{!4, !5, !6}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d<float, sample>", !"air.arg_name", !"tex"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
!8 = !{i32 2, i32 5, i32 0}
!9 = !{!"Metal", i32 3, i32 0, i32 0}

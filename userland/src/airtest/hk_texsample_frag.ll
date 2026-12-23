; SPDX-License-Identifier: MIT
; Copyright (c) 2026 the HakiOS authors (Scion).
;
; M3b texture-sample test fragment stage (gl1032), hand-written as AIR like
; tools/air/argbuf_direct.ll. It is this shader:
;
;     fragment float4 hk_texsample_frag(float4 pos [[position]],
;                                       texture2d<float> t [[texture(0)]],
;                                       sampler s [[sampler(0)]]) {
;         return t.sample(s, float2(0.5, 0.5));
;     }
;
; The sample is the 9-argument form the corpus uses: the texture, the sampler,
; the coordinate, the offset flag and offset, the level flag and level, the
; minimum LOD and a trailing zero. The texture is an argument of role air.texture
; at index 0 with air.sample, the sampler an argument of role air.sampler at
; index 1 (its own kind's index 0).

source_filename = "hk_texsample_frag"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

%struct._texture_2d_t = type opaque
%struct._sampler_t = type opaque

define <{ <4 x float> }> @hk_texsample_frag(<4 x float> %pos, %struct._texture_2d_t addrspace(1)* %t, %struct._sampler_t addrspace(2)* %s) local_unnamed_addr {
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* %t, %struct._sampler_t addrspace(2)* %s, <2 x float> <float 5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %o = insertvalue <{ <4 x float> }> undef, <4 x float> %v, 0
  ret <{ <4 x float> }> %o
}

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)*, %struct._sampler_t addrspace(2)*, <2 x float>, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr

!air.fragment = !{!0}
!air.version = !{!8}
!air.language_version = !{!9}

!0 = !{<{ <4 x float> }> (<4 x float>, %struct._texture_2d_t addrspace(1)*, %struct._sampler_t addrspace(2)*)* @hk_texsample_frag, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!3 = !{!4, !5, !6}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"tex"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
!8 = !{i32 2, i32 5, i32 0}
!9 = !{!"Metal", i32 3, i32 0, i32 0}

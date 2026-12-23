; SPDX-License-Identifier: MIT
; Copyright (c) 2026 the HakiOS authors (Scion).
;
; M3b multi-texture / multi-sampler slot test fragment stage (gl1033), hand-written
; as AIR like tools/air/argbuf_direct.ll. It is this shader:
;
;     fragment float4 hk_multi_frag(float4 pos [[position]],
;                                   texture2d<float> t0 [[texture(0)]],
;                                   texture2d<float> t2 [[texture(2)]],
;                                   sampler s0 [[sampler(0)]],
;                                   sampler s2 [[sampler(2)]]) {
;         return 0.75 * t0.sample(s0, float2(0.5, 0.5))
;              + 0.25 * t2.sample(s2, float2(0.5, 0.5));
;     }
;
; The texture and sampler slots deliberately leave index 1 empty: the frontend
; passes bound textures/samplers by their Metal slot and the backend must bind
; texture 0 / texture 2 and sampler 0 / sampler 2 at those indices, not pack them
; into 0 and 1 in bindless order.

source_filename = "hk_multi_frag"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

%struct._texture_2d_t = type opaque
%struct._sampler_t = type opaque

define <{ <4 x float> }> @hk_multi_frag(<4 x float> %pos, %struct._texture_2d_t addrspace(1)* %t0, %struct._texture_2d_t addrspace(1)* %t2, %struct._sampler_t addrspace(2)* %s0, %struct._sampler_t addrspace(2)* %s2) local_unnamed_addr {
  %a_r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* %t0, %struct._sampler_t addrspace(2)* %s0, <2 x float> <float 5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %a = extractvalue { <4 x float>, i8 } %a_r, 0
  %b_r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* %t2, %struct._sampler_t addrspace(2)* %s2, <2 x float> <float 5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %b = extractvalue { <4 x float>, i8 } %b_r, 0
  %a75 = fmul <4 x float> %a, <float 7.500000e-01, float 7.500000e-01, float 7.500000e-01, float 7.500000e-01>
  %b25 = fmul <4 x float> %b, <float 2.500000e-01, float 2.500000e-01, float 2.500000e-01, float 2.500000e-01>
  %v = fadd <4 x float> %a75, %b25
  %o = insertvalue <{ <4 x float> }> undef, <4 x float> %v, 0
  ret <{ <4 x float> }> %o
}

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)*, %struct._sampler_t addrspace(2)*, <2 x float>, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr

!air.fragment = !{!0}
!air.version = !{!10}
!air.language_version = !{!11}

!0 = !{<{ <4 x float> }> (<4 x float>, %struct._texture_2d_t addrspace(1)*, %struct._texture_2d_t addrspace(1)*, %struct._sampler_t addrspace(2)*, %struct._sampler_t addrspace(2)*)* @hk_multi_frag, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!3 = !{!4, !5, !6, !7, !8}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t0"}
!6 = !{i32 2, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t2"}
!7 = !{i32 3, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s0"}
!8 = !{i32 4, !"air.sampler", !"air.location_index", i32 2, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s2"}
!10 = !{i32 2, i32 5, i32 0}
!11 = !{!"Metal", i32 3, i32 0, i32 0}

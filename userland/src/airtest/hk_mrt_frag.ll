; SPDX-License-Identifier: MIT
; Copyright (c) 2026 the HakiOS authors (Scion).
;
; M3b MRT test fragment stage (gl1039), hand-written as AIR like
; tools/metal/air/tri_fragment.ll:
;
;     struct Out { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };
;     fragment Out hk_mrt_frag(VOut in [[stage_in]]) {
;         return { in.color, float4(1, 0, 0.25, 0.75) };
;     }
;
; c0 carries the interpolated vertex colour (so target 0 matches hk_attr_frag),
; c1 is a fixed colour that differs from it (RGBA8 bytes ff0040bf), proving the
; second attachment is written through its own output.

source_filename = "hk_mrt_frag"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

define <{ <4 x float>, <4 x float> }> @hk_mrt_frag(<4 x float> %pos, <4 x float> %color) local_unnamed_addr {
  %o0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %color, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float> }> %o0, <4 x float> <float 1.000000e+00, float 0.000000e+00, float 2.500000e-01, float 7.500000e-01>, 1
  ret <{ <4 x float>, <4 x float> }> %o1
}

!air.fragment = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}

!0 = !{<{ <4 x float>, <4 x float> }> (<4 x float>, <4 x float>)* @hk_mrt_frag, !1, !3}
!1 = !{!2, !8}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c0"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_unused", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{i32 1, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!6 = !{i32 2, i32 5, i32 0}
!7 = !{!"Metal", i32 3, i32 0, i32 0}
!8 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c1"}

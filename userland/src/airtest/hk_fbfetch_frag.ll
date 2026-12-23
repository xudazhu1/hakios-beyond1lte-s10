; SPDX-License-Identifier: MIT
; Copyright (c) 2026 the HakiOS authors (Scion).
;
; M3b framebuffer-fetch fragment stage (gl1043), hand-written as AIR like
; tools/metal/air/tri_fb_fs.ll:
;
;     fragment float4 hk_fbfetch_frag(float4 c [[color(0)]]) {
;         return float4(c.g, c.b, c.r, 1.0);   // [[color(0)]] input, read the target as it is
;     }
;
; The colour is read from the bound colour attachment (Metal's programmable
; blending / framebuffer fetch), not from a vertex varying.

source_filename = "hk_fbfetch_frag"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

define <{ <4 x float> }> @hk_fbfetch_frag(<4 x float> %c) local_unnamed_addr {
  %v = shufflevector <4 x float> %c, <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x i32> <i32 1, i32 2, i32 0, i32 7>
  %o = insertvalue <{ <4 x float> }> undef, <4 x float> %v, 0
  ret <{ <4 x float> }> %o
}

!air.fragment = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}

!0 = !{<{ <4 x float> }> (<4 x float>)* @hk_fbfetch_frag, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!3 = !{!4}
!4 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!6 = !{i32 2, i32 5, i32 0}
!7 = !{!"Metal", i32 3, i32 0, i32 0}

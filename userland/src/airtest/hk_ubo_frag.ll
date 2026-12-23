; SPDX-License-Identifier: MIT
; Copyright (c) 2026 the HakiOS authors (Scion).
;
; M3b constant-buffer test fragment stage (gl1024), hand-written as AIR like
; tools/metal/air/tri_fragment.ll. It is this shader:
;
;     fragment float4 hk_ubo_frag(VOut in [[stage_in]],
;                                 constant float4 &tint [[buffer(0)]]) {
;         return in.color * tint;
;     }
;
; Paired with hk_attr_vert: the interpolated colour is multiplied by a float4
; bound through setFragmentBuffer:offset:atIndex:0, so a tint of 0.5 halves
; every pixel's colour if and only if the constant buffer reached the GPU.

source_filename = "hk_ubo_frag"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

define <{ <4 x float> }> @hk_ubo_frag(<4 x float> %pos, <4 x float> %color, ptr addrspace(2) %tint) local_unnamed_addr {
  %t = load <4 x float>, ptr addrspace(2) %tint
  %m = fmul <4 x float> %color, %t
  %o = insertvalue <{ <4 x float> }> undef, <4 x float> %m, 0
  ret <{ <4 x float> }> %o
}

!air.fragment = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}

!0 = !{<{ <4 x float> }> (<4 x float>, <4 x float>, ptr addrspace(2))* @hk_ubo_frag, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!3 = !{!4, !5, !10}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_unused", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{i32 1, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!10 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 2, !"air.buffer_size", i32 16, !"air.read", !"air.arg_type_name", !"float4", !"air.arg_name", !"tint"}
!6 = !{i32 2, i32 5, i32 0}
!7 = !{!"Metal", i32 3, i32 0, i32 0}

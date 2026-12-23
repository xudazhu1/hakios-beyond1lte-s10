; SPDX-License-Identifier: MIT
; Copyright (c) 2026 the HakiOS authors (Scion).
;
; M3b constant-buffer diagnostic fragment stage (gl1025), hand-written as AIR
; like hk_ubo_frag.ll. It is this shader:
;
;     fragment float4 hk_ubo_only_frag(constant float4 &tint [[buffer(0)]]) {
;         return tint;
;     }
;
; It ignores the interpolated vertex colour, so the readback shows the constant
; buffer value itself: 0.25/0.5/0.75 gives 64/128/191 on RGBA8Unorm.

source_filename = "hk_ubo_only_frag"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

define <{ <4 x float> }> @hk_ubo_only_frag(ptr addrspace(2) %tint) local_unnamed_addr {
  %t = load <4 x float>, ptr addrspace(2) %tint
  %o = insertvalue <{ <4 x float> }> undef, <4 x float> %t, 0
  ret <{ <4 x float> }> %o
}

!air.fragment = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}

!0 = !{<{ <4 x float> }> (ptr addrspace(2))* @hk_ubo_only_frag, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!3 = !{!10}
!10 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 2, !"air.buffer_size", i32 16, !"air.read", !"air.arg_type_name", !"float4", !"air.arg_name", !"tint"}
!6 = !{i32 2, i32 5, i32 0}
!7 = !{!"Metal", i32 3, i32 0, i32 0}

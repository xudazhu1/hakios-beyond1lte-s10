; SPDX-License-Identifier: MIT
; Copyright (c) 2026 the HakiOS authors (Scion).
;
; M3b vertex-buffer test vertex stage (gl1023), hand-written as AIR like
; tools/metal/air/tri_vertex.ll. It is this shader:
;
;     struct VOut { float4 position [[position]]; float4 color; };
;     vertex VOut hk_attr_vert(float4 position [[attribute(0)]],
;                              float4 color [[attribute(1)]]) {
;         return { position, color };
;     }
;
; Two stage_in attributes (locations 0 and 1) so the Metal API draws through an
; MTLVertexDescriptor and a vertex buffer; the fragment stage interpolates the
; colour across the triangle.

source_filename = "hk_attr_vert"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

%VOut = type <{ <4 x float>, <4 x float> }>

define %VOut @hk_attr_vert(<4 x float> %position, <4 x float> %color) local_unnamed_addr {
  %o0 = insertvalue %VOut undef, <4 x float> %position, 0
  %o = insertvalue %VOut %o0, <4 x float> %color, 1
  ret %VOut %o
}

!air.vertex = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}

!0 = !{%VOut (<4 x float>, <4 x float>)* @hk_attr_vert, !1, !4}
!1 = !{!2, !3}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{!8, !9}
!6 = !{i32 2, i32 5, i32 0}
!7 = !{!"Metal", i32 3, i32 0, i32 0}
!8 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!9 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}

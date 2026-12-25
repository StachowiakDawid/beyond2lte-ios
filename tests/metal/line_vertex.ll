; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_lines.py. In Metal it would be
;   vertex float4 line_vertex(uint i [[vertex_id]]) {     // rows 1, 3, 5 and 7 of 16, x from 3 to 11
;     float x = i & 1 ? 11 : 3, y = float(i & ~1u) + 1.5;
;     return float4(x / 8 - 1, 1 - y / 8, 0, 1);
;   }
source_filename = "line_vertex"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float> }> @line_vertex(i32 %i) {
  %bx = and i32 %i, 1
  %by = and i32 %i, 30
  %fx = call float @air.convert.f.f32.u.i32(i32 %bx)
  %fy = call float @air.convert.f.f32.u.i32(i32 %by)
  %x = fadd float %fx, -6.25e-01
  %y8 = fmul float %fy, -1.25e-01
  %y = fadd float %y8, 8.125e-01
  %p0 = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %x, i64 0
  %p1 = insertelement <4 x float> %p0, float %y, i64 1
  %o = insertvalue <{ <4 x float> }> undef, <4 x float> %p1, 0
  ret <{ <4 x float> }> %o
}

declare float @air.convert.f.f32.u.i32(i32)

!air.vertex = !{!2}
!2 = !{ptr @line_vertex, !3, !5}
!3 = !{!4}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!6}
!6 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!air.version = !{!0}
!air.language_version = !{!1}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}

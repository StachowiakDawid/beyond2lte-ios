; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_clip.py. In Metal it would be
;   struct Out { float4 position [[position]]; float clipDistance [[clip_distance]] [2]; };
;   vertex Out clip_vertex(uint i [[vertex_id]]) {        // a strip over the whole target
;     float x = float(i & 1) * 2 - 1, y = float(i >> 1) * 2 - 1;
;     return { float4(x, y, 0, 1), { x + 0.5, 0.25 - y } };   // keeps x >= -0.5 and y <= 0.25
;   }
source_filename = "clip_vertex"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, [2 x float] }> @clip_vertex(i32 %i) {
  %bx = and i32 %i, 1
  %by = lshr i32 %i, 1
  %fx = call float @air.convert.f.f32.u.i32(i32 %bx)
  %fy = call float @air.convert.f.f32.u.i32(i32 %by)
  %x2 = fmul float %fx, 2.0
  %y2 = fmul float %fy, 2.0
  %x = fadd float %x2, -1.0
  %y = fadd float %y2, -1.0
  %p0 = insertelement <4 x float> <float undef, float undef, float 0.0, float 1.0>, float %x, i64 0
  %p1 = insertelement <4 x float> %p0, float %y, i64 1
  %d0 = fadd float %x, 5.0e-01
  %d1 = fsub float 2.5e-01, %y
  %c0 = insertvalue [2 x float] poison, float %d0, 0
  %c1 = insertvalue [2 x float] %c0, float %d1, 1
  %o0 = insertvalue <{ <4 x float>, [2 x float] }> undef, <4 x float> %p1, 0
  %o1 = insertvalue <{ <4 x float>, [2 x float] }> %o0, [2 x float] %c1, 1
  ret <{ <4 x float>, [2 x float] }> %o1
}

declare float @air.convert.f.f32.u.i32(i32)

!air.vertex = !{!2}
!2 = !{ptr @clip_vertex, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.clip_distance", !"air.clip_distance_array_size", i32 2, !"air.arg_type_name", !"float", !"air.arg_name", !"clipDistance"}
!6 = !{!7}
!7 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!air.version = !{!0}
!air.language_version = !{!1}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}

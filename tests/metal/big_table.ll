; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_tables.py. In Metal it would be
;   constant float big[300] = { 0, 0, ..., 1 };          // over 1 KiB: goes to scratch memory
;   fragment half4 big_table(float4 p [[position]]) { return half4(big[uint(p.x)], 1, 1, 1); }
source_filename = "big_table"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

@big = internal unnamed_addr addrspace(2) constant <{ [299 x float], float }> <{ [299 x float] zeroinitializer, float 1.0 }>, align 4

define <4 x half> @big_table(<4 x float> %p) {
  %x = extractelement <4 x float> %p, i64 0
  %i = call i32 @air.convert.u.i32.f.f32(float %x)
  %i64 = zext i32 %i to i64
  %at = getelementptr inbounds [300 x float], ptr addrspace(2) @big, i64 0, i64 %i64
  %v = load float, ptr addrspace(2) %at, align 4
  %h = fptrunc float %v to half
  %c = insertelement <4 x half> splat (half 1.0), half %h, i64 0
  ret <4 x half> %c
}

declare i32 @air.convert.u.i32.f.f32(float)

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}
!2 = !{ptr @big_table, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!5 = !{!6}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}

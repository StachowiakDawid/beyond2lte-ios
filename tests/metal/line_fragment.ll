; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_lines.py:
;   fragment float4 line_fragment() { return float4(1, 0.5, 0.25, 1); }
source_filename = "line_fragment"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @line_fragment() {
  ret <4 x float> <float 1.0, float 5.0e-01, float 2.5e-01, float 1.0>
}

!air.fragment = !{!2}
!2 = !{ptr @line_fragment, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{}
!air.version = !{!0}
!air.language_version = !{!1}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}

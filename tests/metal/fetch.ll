; SPDX-License-Identifier: BSD-2-Clause
; What Metal's compiler makes of
;   fragment half4 b2l_fetch(half4 seen [[color(0)]]) { return seen * 0.5h; }
; written by hand for tests/test_metal_fetch.py: a shader that reads its render target.
source_filename = "b2l_fetch"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-ios26.6.0"

define <4 x half> @b2l_fetch(<4 x half> %0) {
  %2 = fmul fast <4 x half> %0, splat (half 5.000000e-01)
  ret <4 x half> %2
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.compile_options = !{!2}
!air.fragment = !{!3}

!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 4, i32 0, i32 0}
!2 = !{!"air.compile.framebuffer_fetch_enable"}
!3 = !{ptr @b2l_fetch, !4, !6}
!4 = !{!5}
!5 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!6 = !{!7}
!7 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"half4", !"air.arg_name", !"seen"}

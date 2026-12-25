; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_branches.py. In Metal it would be
;   struct Out { float4 color [[color(0)]]; float depth [[depth(any)]]; };
;   fragment Out branch_flags(float4 at [[position]]) {
;     if (at.x < 4 || at.y < 4) return { float4(at.x / 16, at.y / 16, 0.5, 1), 0.25 };
;     return { float4(0.25, 0, 0, 1), 0.75 };
;   }
; "hit" is reached from two blocks, so nir_lower_goto_ifs keeps a flag in a local variable.
source_filename = "branch_flags"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, float }> @branch_flags(<4 x float> %at) {
  %x = extractelement <4 x float> %at, i64 0
  %y = extractelement <4 x float> %at, i64 1
  %left = fcmp olt float %x, 4.0
  br i1 %left, label %hit, label %ask

ask:
  %top = fcmp olt float %y, 4.0
  br i1 %top, label %hit, label %done

hit:
  %xs = fmul float %x, 6.25e-02
  %ys = fmul float %y, 6.25e-02
  %v0 = insertelement <4 x float> <float undef, float undef, float 0.5, float 1.0>, float %xs, i64 0
  %v1 = insertelement <4 x float> %v0, float %ys, i64 1
  br label %done

done:
  %c = phi <4 x float> [ %v1, %hit ], [ <float 0.25, float 0.0, float 0.0, float 1.0>, %ask ]
  %d = phi float [ 0.25, %hit ], [ 0.75, %ask ]
  %r0 = insertvalue <{ <4 x float>, float }> undef, <4 x float> %c, 0
  %r1 = insertvalue <{ <4 x float>, float }> %r0, float %d, 1
  ret <{ <4 x float>, float }> %r1
}

!air.fragment = !{!2}
!2 = !{ptr @branch_flags, !3, !5}
!3 = !{!4, !7}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!7 = !{!"air.depth", !"air.depth_qualifier", !"air.any", !"air.arg_type_name", !"float"}
!5 = !{!6}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!air.version = !{!0}
!air.language_version = !{!1}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}

; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_clip.py. In Metal it would be
;   fragment float4 clip_fragment(float4 at [[position]]) {
;     uint w = pack_float_to_unorm4x8(float4(1, at.x / 16, at.y / 16, 0.2));
;     return float4(w & 255, w >> 8 & 255, w >> 16 & 255, w >> 24);
;   }
source_filename = "clip_fragment"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @clip_fragment(<4 x float> %at) {
  %x = extractelement <4 x float> %at, i64 0
  %y = extractelement <4 x float> %at, i64 1
  %xs = fmul float %x, 6.25e-02
  %ys = fmul float %y, 6.25e-02
  %v0 = insertelement <4 x float> <float 1.0, float undef, float undef, float 0x3FC99999A0000000>, float %xs, i64 1
  %v1 = insertelement <4 x float> %v0, float %ys, i64 2
  %w = call i32 @air.pack.unorm4x8.v4f32(<4 x float> %v1)
  %b0 = and i32 %w, 255
  %s1 = lshr i32 %w, 8
  %b1 = and i32 %s1, 255
  %s2 = lshr i32 %w, 16
  %b2 = and i32 %s2, 255
  %b3 = lshr i32 %w, 24
  %f0 = call float @air.convert.f.f32.u.i32(i32 %b0)
  %f1 = call float @air.convert.f.f32.u.i32(i32 %b1)
  %f2 = call float @air.convert.f.f32.u.i32(i32 %b2)
  %f3 = call float @air.convert.f.f32.u.i32(i32 %b3)
  %r0 = insertelement <4 x float> undef, float %f0, i64 0
  %r1 = insertelement <4 x float> %r0, float %f1, i64 1
  %r2 = insertelement <4 x float> %r1, float %f2, i64 2
  %r3 = insertelement <4 x float> %r2, float %f3, i64 3
  ret <4 x float> %r3
}

declare i32 @air.pack.unorm4x8.v4f32(<4 x float>)
declare float @air.convert.f.f32.u.i32(i32)

!air.fragment = !{!2}
!2 = !{ptr @clip_fragment, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!air.version = !{!0}
!air.language_version = !{!1}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}

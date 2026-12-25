; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_levels.py. In Metal it would be
;   struct In { uint level; float angle; };
;   kernel void level_write(texture2d<float, access::write> target [[texture(0)]],
;                           constant In &in [[buffer(0)]], uint2 at [[thread_position_in_grid]],
;                           device float *cosine [[buffer(1)]]) {
;     float s = sincos(in.angle, *cosine);   // softpipe has no scratch memory for a local
;     target.write(float4(target.get_width(in.level), target.get_height(in.level), s, *cosine), at, in.level);
;   }
source_filename = "level_write"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

%struct.In = type { i32, float }

define void @level_write(ptr addrspace(1) %target, ptr addrspace(2) %in, <2 x i32> %at, ptr addrspace(1) %cosine) {
  %level = load i32, ptr addrspace(2) %in, align 4
  %angle_at = getelementptr inbounds %struct.In, ptr addrspace(2) %in, i64 0, i32 1
  %angle = load float, ptr addrspace(2) %angle_at, align 4
  %s = call float @air.fast_sincos.f32(float %angle, ptr addrspace(1) %cosine)
  %c = load float, ptr addrspace(1) %cosine, align 4
  %w = call i32 @air.get_width_texture_2d(ptr addrspace(1) %target, i32 %level)
  %h = call i32 @air.get_height_texture_2d(ptr addrspace(1) %target, i32 %level)
  %wf = call float @air.convert.f.f32.u.i32(i32 %w)
  %hf = call float @air.convert.f.f32.u.i32(i32 %h)
  %v0 = insertelement <4 x float> undef, float %wf, i64 0
  %v1 = insertelement <4 x float> %v0, float %hf, i64 1
  %v2 = insertelement <4 x float> %v1, float %s, i64 2
  %v3 = insertelement <4 x float> %v2, float %c, i64 3
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %target, <2 x i32> %at, <4 x float> %v3, i32 %level, i32 2)
  ret void
}

declare float @air.fast_sincos.f32(float, ptr addrspace(1))
declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_2d(ptr addrspace(1), i32)
declare float @air.convert.f.f32.u.i32(i32)
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}
!2 = !{ptr @level_write, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"target"}
!6 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"In", !"air.arg_name", !"in"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"at"}
!8 = !{i32 3, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"cosine"}

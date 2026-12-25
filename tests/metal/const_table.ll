; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_tables.py. In Metal it would be
;   constant float2 pairs[5] = {...};  constant uchar bytes[7] = {...};
;   struct Row { float f; packed_float3 v; uint n; };  constant Row rows[3] = {...};
;   kernel void const_table(device float4 *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {
;     out[2 * i] = float4(pairs[i % 5], bytes[i % 7], pairs[3].y);
;     out[2 * i + 1] = float4(rows[i % 3].f, rows[i % 3].v[1], rows[i % 3].n, rows[i % 3].v[2]);
;   }
source_filename = "const_table"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

%struct.Row = type { float, [3 x float], i32 }

@pairs = internal unnamed_addr addrspace(2) constant [5 x <2 x float>] [<2 x float> <float 1.5, float -2.0>, <2 x float> <float 3.0, float 4.25>, <2 x float> zeroinitializer, <2 x float> <float -7.0, float 8.5>, <2 x float> splat (float 9.0)], align 8
@bytes = internal unnamed_addr addrspace(2) constant [7 x i8] c"\01\FF\03\64\05\06\2A", align 1
@rows = internal unnamed_addr addrspace(2) constant [3 x %struct.Row] [%struct.Row { float 1.0e+01, [3 x float] [float 1.1e+01, float 1.2e+01, float 1.3e+01], i32 65535 }, %struct.Row zeroinitializer, %struct.Row { float 3.0e+01, [3 x float] [float 3.1e+01, float 3.2e+01, float 3.3e+01], i32 34 }], align 4

define void @const_table(ptr addrspace(1) %out, i32 %i) {
  %i5 = urem i32 %i, 5
  %x5 = zext i32 %i5 to i64
  %pair_at = getelementptr inbounds [5 x <2 x float>], ptr addrspace(2) @pairs, i64 0, i64 %x5
  %pair = load <2 x float>, ptr addrspace(2) %pair_at, align 8
  %i7 = urem i32 %i, 7
  %x7 = zext i32 %i7 to i64
  %byte_at = getelementptr inbounds [7 x i8], ptr addrspace(2) @bytes, i64 0, i64 %x7
  %byte = load i8, ptr addrspace(2) %byte_at, align 1
  %byte32 = zext i8 %byte to i32
  %bytef = call float @air.convert.f.f32.u.i32(i32 %byte32)
  %fixed_at = getelementptr inbounds [5 x <2 x float>], ptr addrspace(2) @pairs, i64 0, i64 3
  %fixed = load <2 x float>, ptr addrspace(2) %fixed_at, align 8
  %a = extractelement <2 x float> %pair, i64 0
  %b = extractelement <2 x float> %pair, i64 1
  %d = extractelement <2 x float> %fixed, i64 1
  %v0 = insertelement <4 x float> undef, float %a, i64 0
  %v1 = insertelement <4 x float> %v0, float %b, i64 1
  %v2 = insertelement <4 x float> %v1, float %bytef, i64 2
  %v3 = insertelement <4 x float> %v2, float %d, i64 3
  %first = shl i32 %i, 1
  %first64 = zext i32 %first to i64
  %first_at = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %first64
  store <4 x float> %v3, ptr addrspace(1) %first_at, align 16
  %i3 = urem i32 %i, 3
  %x3 = zext i32 %i3 to i64
  %f_at = getelementptr inbounds [3 x %struct.Row], ptr addrspace(2) @rows, i64 0, i64 %x3, i32 0
  %f = load float, ptr addrspace(2) %f_at, align 4
  %y_at = getelementptr inbounds [3 x %struct.Row], ptr addrspace(2) @rows, i64 0, i64 %x3, i32 1, i64 1
  %y = load float, ptr addrspace(2) %y_at, align 4
  %z_at = getelementptr inbounds [3 x %struct.Row], ptr addrspace(2) @rows, i64 0, i64 %x3, i32 1, i64 2
  %z = load float, ptr addrspace(2) %z_at, align 4
  %n_at = getelementptr inbounds [3 x %struct.Row], ptr addrspace(2) @rows, i64 0, i64 %x3, i32 2
  %n = load i32, ptr addrspace(2) %n_at, align 4
  %nf = call float @air.convert.f.f32.u.i32(i32 %n)
  %w0 = insertelement <4 x float> undef, float %f, i64 0
  %w1 = insertelement <4 x float> %w0, float %y, i64 1
  %w2 = insertelement <4 x float> %w1, float %nf, i64 2
  %w3 = insertelement <4 x float> %w2, float %z, i64 3
  %second = or i32 %first, 1
  %second64 = zext i32 %second to i64
  %second_at = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %second64
  store <4 x float> %w3, ptr addrspace(1) %second_at, align 16
  ret void
}

declare float @air.convert.f.f32.u.i32(i32)

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}
!2 = !{ptr @const_table, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}

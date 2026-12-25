; SPDX-License-Identifier: BSD-2-Clause
; Written by hand for tests/test_metal_choice.py. In Metal it would be
;   static float4 look(texture2d<float> t, uint2 at) {
;     return is_null_texture(t) ? float4(-1) : t.read(at);
;   }
;   kernel void texture_choice(texture2d<float> a [[texture(0)]], ... d [[texture(3)]],
;                              constant int &pick [[buffer(0)]], device Out &out [[buffer(1)]]) {
;     texture2d<float> t;                    // as one phi, two of whose operands are the
;     switch (pick) { case 0: t = a; break;  // textures and the third a choice of three
;                     case 1: t = b; break;
;                     default: t = pick == 2 ? c : pick == 3 ? d : texture2d<float>(); }
;     out.seen = look(t, uint2(1, 2));
;     out.null = int4(is_null_texture(a), is_null_texture(d), 0, 0);
;     out.ints = int4(max(pick - 2, 0), min(pick - 2, 0), max(uint(pick - 2), 1u), abs(pick - 2));
;   }
source_filename = "texture_choice"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx15.0.0"

%struct.Out = type { <4 x float>, <4 x i32>, <4 x i32> }

define internal fastcc <4 x float> @look(ptr addrspace(1) %t, <2 x i32> %at) {
  %none = tail call i1 @air.is_null_texture_2d(ptr addrspace(1) %t)
  br i1 %none, label %out, label %read
read:
  %r = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t, <2 x i32> %at, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  br label %out
out:
  %res = phi <4 x float> [ <float -1.0, float -1.0, float -1.0, float -1.0>, %0 ], [ %v, %read ]
  ret <4 x float> %res
}

define void @texture_choice(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %c, ptr addrspace(1) %d, ptr addrspace(2) %in, ptr addrspace(1) %out) {
entry:
  %pick = load i32, ptr addrspace(2) %in, align 4
  switch i32 %pick, label %more [
    i32 0, label %join
    i32 1, label %second
  ]
second:
  br label %join
more:
  %null = tail call ptr addrspace(1) @air.get_null_texture_2d()
  %is3 = icmp eq i32 %pick, 3
  %t3 = select i1 %is3, ptr addrspace(1) %d, ptr addrspace(1) %null
  %is2 = icmp eq i32 %pick, 2
  %t2 = select i1 %is2, ptr addrspace(1) %c, ptr addrspace(1) %t3
  br label %join
join:
  %t = phi ptr addrspace(1) [ %a, %entry ], [ %b, %second ], [ %t2, %more ]
  %seen = tail call fastcc <4 x float> @look(ptr addrspace(1) %t, <2 x i32> <i32 1, i32 2>)
  store <4 x float> %seen, ptr addrspace(1) %out, align 16
  %na = tail call i1 @air.is_null_texture_2d(ptr addrspace(1) %a)
  %nd = tail call i1 @air.is_null_texture_2d(ptr addrspace(1) %d)
  %na32 = zext i1 %na to i32
  %nd32 = zext i1 %nd to i32
  %n0 = insertelement <4 x i32> zeroinitializer, i32 %na32, i64 0
  %n1 = insertelement <4 x i32> %n0, i32 %nd32, i64 1
  %off = sub i32 %pick, 2
  %null_at = getelementptr inbounds %struct.Out, ptr addrspace(1) %out, i64 0, i32 1
  store <4 x i32> %n1, ptr addrspace(1) %null_at, align 16
  %i0 = tail call i32 @llvm.smax.i32(i32 %off, i32 0)
  %i1 = tail call i32 @llvm.smin.i32(i32 %off, i32 0)
  %i2 = tail call i32 @llvm.umax.i32(i32 %off, i32 1)
  %i3 = tail call i32 @llvm.abs.i32(i32 %off, i1 false)
  %v0 = insertelement <4 x i32> undef, i32 %i0, i64 0
  %v1 = insertelement <4 x i32> %v0, i32 %i1, i64 1
  %v2 = insertelement <4 x i32> %v1, i32 %i2, i64 2
  %v3 = insertelement <4 x i32> %v2, i32 %i3, i64 3
  %ints_at = getelementptr inbounds %struct.Out, ptr addrspace(1) %out, i64 0, i32 2
  store <4 x i32> %v3, ptr addrspace(1) %ints_at, align 16
  ret void
}

declare i1 @air.is_null_texture_2d(ptr addrspace(1))
declare ptr addrspace(1) @air.get_null_texture_2d()
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)
declare i32 @llvm.smax.i32(i32, i32)
declare i32 @llvm.smin.i32(i32, i32)
declare i32 @llvm.umax.i32(i32, i32)
declare i32 @llvm.abs.i32(i32, i1)

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}
!2 = !{ptr @texture_choice, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9, !10}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"a"}
!6 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"b"}
!7 = !{i32 2, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"c"}
!8 = !{i32 3, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"d"}
!9 = !{i32 4, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"pick"}
!10 = !{i32 5, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 48, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Out", !"air.arg_name", !"out"}

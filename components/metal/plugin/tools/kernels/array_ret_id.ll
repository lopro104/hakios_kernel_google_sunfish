; array_ret_id: a kernel that calls a function of its module whose result is an array of numbers, as CMImaging's
; StyleEngineCreateLinearSystem::PolyExpandInput calls gather3Pixels ([3 x <4 x float>]). Each element comes back
; through a parameter of its own (air_to_nir.c, ret_in_members). Hand-written, ours, MIT.
;
;     static array<uint, 3> three(uint i) { return i > 7 ? {i, i * 3, 9} : {i + 1, 4, i}; }
;     kernel void array_ret_id(device uint *out [[buffer(0)]], uint gid [[thread_position_in_grid]])
;     { array<uint, 3> r = three(gid); out[gid] = r[0] + r[1] * 16 + r[2] * 256; }

source_filename = "array_ret_id"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define internal fastcc [3 x i32] @three(i32 %i) noinline {
  %big = icmp ugt i32 %i, 7
  br i1 %big, label %a, label %b
a:
  %m = mul i32 %i, 3
  %a0 = insertvalue [3 x i32] poison, i32 %i, 0
  %a1 = insertvalue [3 x i32] %a0, i32 %m, 1
  %a2 = insertvalue [3 x i32] %a1, i32 9, 2
  ret [3 x i32] %a2
b:
  %p = add i32 %i, 1
  %b0 = insertvalue [3 x i32] poison, i32 %p, 0
  %b1 = insertvalue [3 x i32] %b0, i32 4, 1
  %b2 = insertvalue [3 x i32] %b1, i32 %i, 2
  ret [3 x i32] %b2
}

define void @array_ret_id(ptr addrspace(1) nocapture noundef writeonly %out, i32 noundef %gid) {
  %r = tail call fastcc [3 x i32] @three(i32 %gid)
  %x = extractvalue [3 x i32] %r, 0
  %y = extractvalue [3 x i32] %r, 1
  %z = extractvalue [3 x i32] %r, 2
  %y16 = mul i32 %y, 16
  %z256 = mul i32 %z, 256
  %s = add i32 %x, %y16
  %v = add i32 %s, %z256
  %t = zext i32 %gid to i64
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %v, ptr addrspace(1) %po, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @array_ret_id, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}

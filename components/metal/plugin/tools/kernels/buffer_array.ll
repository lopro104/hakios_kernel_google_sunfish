; buffer_array, the AIR side: one argument that is a run of buffers, as the LLVM IR
; a Metal compiler would emit for
;
;     kernel void buffer_array(array_ref<device uint*> bufs [[buffer(0)]] /* 3 of them */,
;                              uint gid [[thread_position_in_grid]])
;     {
;       array_ref<device uint*> ref(bufs, 3);        // a constructor, called: a pointer stored through `this`
;       device uint* out = ref[2];                   // a buffer by a fixed number
;       uint tmp[4];
;       for (thread uint* p = tmp; p != tmp + 4; p++) *p = gid;   // two pointers into one local
;       out[gid] = ref[gid & 1][gid] + tmp[gid & 3];              // a buffer chosen at run time
;     }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
;
; Why it exists: the parameter is a pointer in address space 0 to the buffers'
; pointers, cast to address space 8 and kept in a local before it is read
; (MPSNDArray's kernels, MPSImage's histograms). The front end took it for a
; buffer of numbers and refused the pointers loaded from it. With buffer 0 full
; of 100 + w and buffer 1 of 200 + w, out[g] is 2g + 100 for even g, 2g + 200 for
; odd: the wrong element or a loop that ends early moves it.
source_filename = "buffer_array"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

; array_ref's constructor: it leaves a pointer in a local of its caller
define internal void @make(ptr %this, ptr addrspace(8) %p, i64 %n) {
  store ptr addrspace(8) %p, ptr %this, align 8
  %np = getelementptr inbounds { ptr addrspace(8), i64 }, ptr %this, i64 0, i32 1
  store i64 %n, ptr %np, align 8
  ret void
}

define void @buffer_array(ptr %bufs, i32 %gid) local_unnamed_addr {
entry:
  %ref = alloca { ptr addrspace(8), i64 }, align 8
  %tmp = alloca [4 x i32], align 4
  %cast = addrspacecast ptr %bufs to ptr addrspace(8)
  call void @make(ptr %ref, ptr addrspace(8) %cast, i64 3)
  %end = getelementptr inbounds i32, ptr %tmp, i64 4
  br label %fill

fill:
  %p = phi ptr [ %tmp, %entry ], [ %pn, %fill ]
  store i32 %gid, ptr %p, align 4
  %pn = getelementptr inbounds i32, ptr %p, i64 1
  %stop = icmp eq ptr %pn, %end
  br i1 %stop, label %done, label %fill

done:
  %arr = load ptr addrspace(8), ptr %ref, align 8
  %outp = getelementptr inbounds ptr addrspace(1), ptr addrspace(8) %arr, i64 2
  %out = load ptr addrspace(1), ptr addrspace(8) %outp, align 8
  %odd = and i32 %gid, 1
  %k = zext i32 %odd to i64
  %inp = getelementptr inbounds ptr addrspace(1), ptr addrspace(8) %arr, i64 %k
  %in = load ptr addrspace(1), ptr addrspace(8) %inp, align 8
  %g = zext i32 %gid to i64
  %inw = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %g
  %a = load i32, ptr addrspace(1) %inw, align 4
  %ti = and i64 %g, 3
  %tp = getelementptr inbounds [4 x i32], ptr %tmp, i64 0, i64 %ti
  %t = load i32, ptr %tp, align 4
  %v = add i32 %a, %t
  %outw = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %g
  store i32 %v, ptr addrspace(1) %outw, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @buffer_array, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 3, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"array_ref<uint>", !"air.arg_name", !"bufs"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}

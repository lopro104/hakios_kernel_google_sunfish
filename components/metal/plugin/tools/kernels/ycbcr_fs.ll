; ycbcr_fs: a two-plane 4:2:0 picture as RGB, what hakios_metal_cb_convert_ycbcr draws a video frame's copy with.
;
;     fragment float4 ycbcr_fs(float4 pos [[position]], texture2d<float, access::read> luma [[texture(0)]],
;                              texture2d<float, access::read> chroma [[texture(1)]], constant float4 *m [[buffer(0)]])
;     {
;       uint2 p = uint2(pos.xy);
;       float4 c = float4(luma.read(p).x, chroma.read(p / 2).xy, 1);
;       return float4(dot(m[0], c), dot(m[1], c), dot(m[2], c), 1);   // the target's UNORM clamps
;     }
;
; Each 2x2 block of luma takes its one chroma sample, as the processor's loop did (-hakiosConvertYCbCr).
; Hand-written, ours, MIT: nothing in it comes from Apple; the metadata's shape is tex_copy.ll's and tri_cflat_fs.ll's.

source_filename = "ycbcr_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)

define <4 x float> @ycbcr_fs(<4 x float> %pos, ptr addrspace(1) %luma, ptr addrspace(1) %chroma, ptr addrspace(2) %m) local_unnamed_addr {
  %xy = shufflevector <4 x float> %pos, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %p = fptoui <2 x float> %xy to <2 x i32>
  %h = lshr <2 x i32> %p, <i32 1, i32 1>
  %yr = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %luma, <2 x i32> %p, i32 0, i32 0)
  %yv = extractvalue { <4 x float>, i8 } %yr, 0
  %y = extractelement <4 x float> %yv, i64 0
  %cr4 = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %chroma, <2 x i32> %h, i32 0, i32 0)
  %cv = extractvalue { <4 x float>, i8 } %cr4, 0
  %cb = extractelement <4 x float> %cv, i64 0
  %cr = extractelement <4 x float> %cv, i64 1
  %rp = getelementptr inbounds <4 x float>, ptr addrspace(2) %m, i64 0
  %rm = load <4 x float>, ptr addrspace(2) %rp, align 16
  %rm0 = extractelement <4 x float> %rm, i64 0
  %rt0 = fmul float %rm0, %y
  %rm1 = extractelement <4 x float> %rm, i64 1
  %rt1 = fmul float %rm1, %cb
  %rm2 = extractelement <4 x float> %rm, i64 2
  %rt2 = fmul float %rm2, %cr
  %rm3 = extractelement <4 x float> %rm, i64 3
  %rs0 = fadd float %rt0, %rt1
  %rs1 = fadd float %rs0, %rt2
  %r = fadd float %rs1, %rm3
  %gp = getelementptr inbounds <4 x float>, ptr addrspace(2) %m, i64 1
  %gm = load <4 x float>, ptr addrspace(2) %gp, align 16
  %gm0 = extractelement <4 x float> %gm, i64 0
  %gt0 = fmul float %gm0, %y
  %gm1 = extractelement <4 x float> %gm, i64 1
  %gt1 = fmul float %gm1, %cb
  %gm2 = extractelement <4 x float> %gm, i64 2
  %gt2 = fmul float %gm2, %cr
  %gm3 = extractelement <4 x float> %gm, i64 3
  %gs0 = fadd float %gt0, %gt1
  %gs1 = fadd float %gs0, %gt2
  %g = fadd float %gs1, %gm3
  %bp = getelementptr inbounds <4 x float>, ptr addrspace(2) %m, i64 2
  %bm = load <4 x float>, ptr addrspace(2) %bp, align 16
  %bm0 = extractelement <4 x float> %bm, i64 0
  %bt0 = fmul float %bm0, %y
  %bm1 = extractelement <4 x float> %bm, i64 1
  %bt1 = fmul float %bm1, %cb
  %bm2 = extractelement <4 x float> %bm, i64 2
  %bt2 = fmul float %bm2, %cr
  %bm3 = extractelement <4 x float> %bm, i64 3
  %bs0 = fadd float %bt0, %bt1
  %bs1 = fadd float %bs0, %bt2
  %b = fadd float %bs1, %bm3
  %o0 = insertelement <4 x float> <float poison, float poison, float poison, float 1.000000e+00>, float %r, i64 0
  %o1 = insertelement <4 x float> %o0, float %g, i64 1
  %o2 = insertelement <4 x float> %o1, float %b, i64 2
  ret <4 x float> %o2
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @ycbcr_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"luma"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"chroma"}
!9 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 48, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"m"}

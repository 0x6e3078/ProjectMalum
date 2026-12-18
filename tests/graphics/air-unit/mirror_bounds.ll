; Pointer buffer arguments read through offsets that do and do not bound (mfrp_buffer_reads ptr_*):
; buffer(1) by vertex_id, buffer(2) and buffer(4) at constant offsets, buffer(3) at an offset
; loaded from memory, buffer(5) by a ushort instance_id, buffer(6) by vertex_id - 1 (wraps).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%rect = type { <2 x float>, <2 x float>, <4 x half> }

define <4 x float> @bounds_vertex(i32 %vid, i16 %inst, ptr addrspace(1) %verts, ptr addrspace(2) %mvp,
                                  ptr addrspace(1) %lut, ptr addrspace(2) %sel, ptr addrspace(2) %rects,
                                  ptr addrspace(1) %prev) {
  %vz = zext i32 %vid to i64
  %vp = getelementptr inbounds <4 x float>, ptr addrspace(1) %verts, i64 %vz
  %vv = load <4 x float>, ptr addrspace(1) %vp, align 16
  %mp = getelementptr inbounds <4 x float>, ptr addrspace(2) %mvp, i64 3
  %mv = load <4 x float>, ptr addrspace(2) %mp, align 16
  %k = load i32, ptr addrspace(2) %sel, align 4
  %kz = zext i32 %k to i64
  %lp = getelementptr inbounds float, ptr addrspace(1) %lut, i64 %kz
  %lv = load float, ptr addrspace(1) %lp, align 4
  %iz = zext i16 %inst to i64
  %rp = getelementptr inbounds %rect, ptr addrspace(2) %rects, i64 %iz, i32 2
  %rv = load <4 x half>, ptr addrspace(2) %rp, align 8
  %pm = add i32 %vid, -1
  %pz = zext i32 %pm to i64
  %pp = getelementptr inbounds float, ptr addrspace(1) %prev, i64 %pz
  %pv = load float, ptr addrspace(1) %pp, align 4
  %rf = fpext <4 x half> %rv to <4 x float>
  %s = fadd float %lv, %pv
  %si = insertelement <4 x float> poison, float %s, i64 0
  %ss = shufflevector <4 x float> %si, <4 x float> poison, <4 x i32> zeroinitializer
  %a = fadd <4 x float> %vv, %mv
  %b = fadd <4 x float> %a, %rf
  %c = fadd <4 x float> %b, %ss
  ret <4 x float> %c
}

define <4 x float> @bounds_fragment() {
  ret <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>
}

!air.vertex = !{!0}
!0 = !{ptr @bounds_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4"}
!3 = !{!4, !5, !6, !7, !8, !9, !10, !11}
!4 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!5 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"inst"}
!6 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"verts"}
!7 = !{i32 3, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"mvp"}
!8 = !{i32 4, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"lut"}
!9 = !{i32 5, !"air.buffer", !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"sel"}
!10 = !{i32 6, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 24, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"rect", !"air.arg_name", !"rects"}
!11 = !{i32 7, !"air.buffer", !"air.location_index", i32 6, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"prev"}
!air.fragment = !{!12}
!12 = !{ptr @bounds_fragment, !13, !15}
!13 = !{!14}
!14 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!15 = !{}

; Exercise both clip slots, an integer vertex fetch and a variable bit selection.
target triple = "air64_v29-apple-macosx27.2.0"

declare i32 @air.extract_bits.u.i32(i32, i32, i32)

define <{ <4 x float>, [6 x float] }> @clip_vertex(<4 x float> %p, <2 x i16> %mask) {
  %word = extractelement <2 x i16> %mask, i32 0
  %offset = extractelement <2 x i16> %mask, i32 1
  %u = zext i16 %word to i32
  %v = zext i16 %offset to i32
  %bit = call i32 @air.extract_bits.u.i32(i32 %u, i32 %v, i32 1)
  %limit = uitofp i32 %bit to float
  %x = extractelement <4 x float> %p, i32 0
  %remaining = fsub float %limit, %x
  %a = insertvalue [6 x float] poison, float %x, 0
  %b = insertvalue [6 x float] %a, float %remaining, 1
  %y = extractelement <4 x float> %p, i32 1
  %z = extractelement <4 x float> %p, i32 2
  %top = fsub float %limit, %y
  %far = fsub float %limit, %z
  %c = insertvalue [6 x float] %b, float %y, 2
  %d = insertvalue [6 x float] %c, float %top, 3
  %e = insertvalue [6 x float] %d, float %z, 4
  %f = insertvalue [6 x float] %e, float %far, 5
  %pos = insertvalue <{ <4 x float>, [6 x float] }> poison, <4 x float> %p, 0
  %out = insertvalue <{ <4 x float>, [6 x float] }> %pos, [6 x float] %f, 1
  ret <{ <4 x float>, [6 x float] }> %out
}

; One distance that is no array, as Apple's compiler writes "float c [[clip_distance]]".
define <{ <4 x float>, float }> @one_vertex(<4 x float> %p, <2 x i16> %mask) {
  %x = extractelement <4 x float> %p, i32 0
  %pos = insertvalue <{ <4 x float>, float }> poison, <4 x float> %p, 0
  %out = insertvalue <{ <4 x float>, float }> %pos, float %x, 1
  ret <{ <4 x float>, float }> %out
}

; Distances that are constants: all of them, in an array the size of no vector, and all zero.
define <{ <4 x float>, [2 x float] }> @fixed_vertex(<4 x float> %p, <2 x i16> %mask) {
  %pos = insertvalue <{ <4 x float>, [2 x float] }> poison, <4 x float> %p, 0
  %out = insertvalue <{ <4 x float>, [2 x float] }> %pos, [2 x float] [float 1.0, float 5.0e-01], 1
  ret <{ <4 x float>, [2 x float] }> %out
}

define <{ <4 x float>, [7 x float] }> @mixed_vertex(<4 x float> %p, <2 x i16> %mask) {
  %x = extractelement <4 x float> %p, i32 0
  %a = insertvalue [7 x float] [float 1.0, float 2.0, float 3.0, float poison, float 5.0, float 6.0, float 7.0], float %x, 3
  %pos = insertvalue <{ <4 x float>, [7 x float] }> poison, <4 x float> %p, 0
  %out = insertvalue <{ <4 x float>, [7 x float] }> %pos, [7 x float] %a, 1
  ret <{ <4 x float>, [7 x float] }> %out
}

define <{ <4 x float>, [8 x float] }> @zero_vertex(<4 x float> %p, <2 x i16> %mask) {
  %pos = insertvalue <{ <4 x float>, [8 x float] }> poison, <4 x float> %p, 0
  %out = insertvalue <{ <4 x float>, [8 x float] }> %pos, [8 x float] zeroinitializer, 1
  ret <{ <4 x float>, [8 x float] }> %out
}

; Distances and the layer: the geometry shader the driver adds has to hand all of them on.
define <{ <4 x float>, [6 x float], i32 }> @layer_vertex(<4 x float> %p, <2 x i16> %mask) {
  %word = extractelement <2 x i16> %mask, i32 0
  %layer = zext i16 %word to i32
  %x = extractelement <4 x float> %p, i32 0
  %y = extractelement <4 x float> %p, i32 1
  %z = extractelement <4 x float> %p, i32 2
  %xy = fadd float %x, %y
  %xz = fadd float %x, %z
  %yz = fadd float %y, %z
  %a = insertvalue [6 x float] poison, float %x, 0
  %b = insertvalue [6 x float] %a, float %y, 1
  %c = insertvalue [6 x float] %b, float %z, 2
  %d = insertvalue [6 x float] %c, float %xy, 3
  %e = insertvalue [6 x float] %d, float %xz, 4
  %f = insertvalue [6 x float] %e, float %yz, 5
  %pos = insertvalue <{ <4 x float>, [6 x float], i32 }> poison, <4 x float> %p, 0
  %cut = insertvalue <{ <4 x float>, [6 x float], i32 }> %pos, [6 x float] %f, 1
  %out = insertvalue <{ <4 x float>, [6 x float], i32 }> %cut, i32 %layer, 2
  ret <{ <4 x float>, [6 x float], i32 }> %out
}

define <{ <4 x float>, [2 x float], i32 }> @layer_mixed_vertex(<4 x float> %p, <2 x i16> %mask) {
  %word = extractelement <2 x i16> %mask, i32 0
  %layer = zext i16 %word to i32
  %x = extractelement <4 x float> %p, i32 0
  %a = insertvalue [2 x float] [float poison, float 1.0], float %x, 0
  %pos = insertvalue <{ <4 x float>, [2 x float], i32 }> poison, <4 x float> %p, 0
  %cut = insertvalue <{ <4 x float>, [2 x float], i32 }> %pos, [2 x float] %a, 1
  %out = insertvalue <{ <4 x float>, [2 x float], i32 }> %cut, i32 %layer, 2
  ret <{ <4 x float>, [2 x float], i32 }> %out
}

define <{ <4 x float>, float, i32 }> @layer_one_vertex(<4 x float> %p, <2 x i16> %mask) {
  %word = extractelement <2 x i16> %mask, i32 0
  %layer = zext i16 %word to i32
  %x = extractelement <4 x float> %p, i32 0
  %pos = insertvalue <{ <4 x float>, float, i32 }> poison, <4 x float> %p, 0
  %cut = insertvalue <{ <4 x float>, float, i32 }> %pos, float %x, 1
  %out = insertvalue <{ <4 x float>, float, i32 }> %cut, i32 %layer, 2
  ret <{ <4 x float>, float, i32 }> %out
}

define <4 x float> @clip_fragment() {
  ret <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>
}

; The same packed bytes are fetched into float and integer attributes.
define <4 x float> @packed_vertex(<2 x float> %xy, <2 x i16> %zw) {
  %f = uitofp <2 x i16> %zw to <2 x float>
  %p = shufflevector <2 x float> %xy, <2 x float> %f, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  ret <4 x float> %p
}

define <{ <4 x half>, float }> @depth_fragment() {
  ret <{ <4 x half>, float }> <{ <4 x half> zeroinitializer, float 0.25 }>
}

; [[front_facing]] taken as an 8-bit integer and truncated to a bool: the bool-to-bool
; conversion must not become b2i1, which the V3D compiler cannot emit.
define <4 x float> @facing_fragment(i8 %facing) {
  %front = trunc i8 %facing to i1
  %side = select i1 %front, float 1.0, float -1.0
  %wide = zext i1 %front to i32
  %wf = uitofp i32 %wide to float
  %c0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %side, i32 0
  %c1 = insertelement <4 x float> %c0, float %wf, i32 1
  ret <4 x float> %c1
}

!air.vertex = !{!0, !11, !22, !25, !28, !31, !34, !37, !39}
!0 = !{ptr @clip_vertex, !1, !4}
!1 = !{!2, !3}
!2 = !{!"air.position", !"air.arg_type_name", !"float4"}
!3 = !{!"air.clip_distance", !"air.clip_distance_array_size", i32 6, !"air.arg_type_name", !"float"}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4"}
!6 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"ushort2"}
!air.fragment = !{!7, !15, !19}
!7 = !{ptr @clip_fragment, !8, !10}
!8 = !{!9}
!9 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!10 = !{}
!11 = !{ptr @packed_vertex, !12, !13}
!12 = !{!2}
!13 = !{!14, !6}
!14 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!15 = !{ptr @depth_fragment, !16, !10}
!16 = !{!17, !18}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!18 = !{!"air.depth", !"air.depth_qualifier", !"air.any", !"air.arg_type_name", !"float"}
!19 = !{ptr @facing_fragment, !8, !20}
!20 = !{!21}
!21 = !{i32 0, !"air.front_facing", !"air.arg_type_name", !"bool"}
!22 = !{ptr @one_vertex, !23, !4}
!23 = !{!2, !24}
!24 = !{!"air.clip_distance", !"air.arg_type_name", !"float"}
!25 = !{ptr @fixed_vertex, !26, !4}
!26 = !{!2, !27}
!27 = !{!"air.clip_distance", !"air.clip_distance_array_size", i32 2, !"air.arg_type_name", !"float"}
!28 = !{ptr @mixed_vertex, !29, !4}
!29 = !{!2, !30}
!30 = !{!"air.clip_distance", !"air.clip_distance_array_size", i32 7, !"air.arg_type_name", !"float"}
!31 = !{ptr @zero_vertex, !32, !4}
!32 = !{!2, !33}
!33 = !{!"air.clip_distance", !"air.clip_distance_array_size", i32 8, !"air.arg_type_name", !"float"}
!34 = !{ptr @layer_vertex, !35, !4}
!35 = !{!2, !3, !36}
!36 = !{!"air.render_target_array_index", !"air.arg_type_name", !"uint"}
!37 = !{ptr @layer_one_vertex, !38, !4}
!38 = !{!2, !24, !36}
!39 = !{ptr @layer_mixed_vertex, !40, !4}
!40 = !{!2, !27, !36}

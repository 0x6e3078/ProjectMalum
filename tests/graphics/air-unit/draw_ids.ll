; vertex_id, instance_id, base_vertex and base_instance, each times 40000, for functions that declare them ushort
; and uint. A ushort product wraps at 16 bits, whatever width the hardware's index has: 2 * 40000 is 14464.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v128:128:128-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define <{ <4 x float>, <4 x i32> }> @ids_ushort(i16 %v, i16 %i, i16 %bv, i16 %bi) {
  %v1 = mul i16 %v, 40000
  %i1 = mul i16 %i, 40000
  %bv1 = mul i16 %bv, 40000
  %bi1 = mul i16 %bi, 40000
  %x = zext i16 %v1 to i32
  %y = zext i16 %i1 to i32
  %z = zext i16 %bv1 to i32
  %w = zext i16 %bi1 to i32
  %a = insertelement <4 x i32> undef, i32 %x, i32 0
  %b = insertelement <4 x i32> %a, i32 %y, i32 1
  %c = insertelement <4 x i32> %b, i32 %z, i32 2
  %d = insertelement <4 x i32> %c, i32 %w, i32 3
  %s = insertvalue <{ <4 x float>, <4 x i32> }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <4 x i32> undef }>, <4 x i32> %d, 1
  ret <{ <4 x float>, <4 x i32> }> %s
}

define <{ <4 x float>, <4 x i32> }> @ids_uint(i32 %v, i32 %i, i32 %bv, i32 %bi) {
  %a = insertelement <4 x i32> undef, i32 %v, i32 0
  %b = insertelement <4 x i32> %a, i32 %i, i32 1
  %c = insertelement <4 x i32> %b, i32 %bv, i32 2
  %d = insertelement <4 x i32> %c, i32 %bi, i32 3
  %e = mul <4 x i32> %d, <i32 40000, i32 40000, i32 40000, i32 40000>
  %s = insertvalue <{ <4 x float>, <4 x i32> }> <{ <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <4 x i32> undef }>, <4 x i32> %e, 1
  ret <{ <4 x float>, <4 x i32> }> %s
}

!air.vertex = !{!0, !1}
!0 = !{ptr @ids_ushort, !2, !5}
!1 = !{ptr @ids_uint, !2, !10}
!2 = !{!3, !4}
!3 = !{!"air.position", !"air.arg_type_name", !"float4"}
!4 = !{!"air.vertex_output", !"user(value)", !"air.arg_type_name", !"uint4", !"air.arg_name", !"value"}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"v"}
!7 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"i"}
!8 = !{i32 2, !"air.base_vertex", !"air.arg_type_name", !"ushort", !"air.arg_name", !"bv"}
!9 = !{i32 3, !"air.base_instance", !"air.arg_type_name", !"ushort", !"air.arg_name", !"bi"}
!10 = !{!11, !12, !13, !14}
!11 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"v"}
!12 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!13 = !{i32 2, !"air.base_vertex", !"air.arg_type_name", !"uint", !"air.arg_name", !"bv"}
!14 = !{i32 3, !"air.base_instance", !"air.arg_type_name", !"uint", !"air.arg_name", !"bi"}

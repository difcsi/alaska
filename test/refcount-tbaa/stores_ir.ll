; Input to refcount_tbaa_ir.sh, store design tbaa: an integer store into the heap is
; counted unless its !tbaa names a non-pointer scalar. The functions named full_* must
; get both barriers (an atomic store's decrement after the exchange it becomes), plain_*
; none (but under --refcount-int-stores, which counts them all).
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

define void @plain_long(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !10
  ret void
}

define void @plain_long_field(ptr %d, i64 %v) {
  %f = getelementptr i8, ptr %d, i64 8
  store i64 %v, ptr %f, align 8, !tbaa !17
  ret void
}

define void @plain_long_vector(ptr %d, <2 x i64> %v) {
  store <2 x i64> %v, ptr %d, align 8, !tbaa !10
  ret void
}

define void @full_untagged(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8
  ret void
}

define void @full_char(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !11
  ret void
}

define void @full_any_pointer(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !12
  ret void
}

define void @full_p1_int(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !13
  ret void
}

; *d = *s of struct box { void *p; }: an i64 copy with the field's pointer tag.
define void @full_box_field(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !15
  ret void
}

define void @full_pointer_vector(ptr %d, <2 x i64> %v) {
  store <2 x i64> %v, ptr %d, align 8, !tbaa !12
  ret void
}

; clang stores a pointer atomically as an untagged i64 (__atomic_store_n, std::atomic<T*>).
define void @full_atomic_untagged(ptr %d, i64 %v) {
  store atomic i64 %v, ptr %d seq_cst, align 8
  ret void
}

define void @plain_atomic_long(ptr %d, i64 %v) {
  store atomic i64 %v, ptr %d seq_cst, align 8, !tbaa !10
  ret void
}

; The new tag format (-new-struct-path-tbaa) names the struct a whole copy is of: its fields
; may be pointers.
define void @full_new_struct(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !34
  ret void
}

define void @plain_new_long(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !36
  ret void
}

!0 = !{!"Simple C/C++ TBAA"}
!1 = !{!"omnipotent char", !0, i64 0}
!2 = !{!"long", !1, i64 0}
!3 = !{!"any pointer", !1, i64 0}
!4 = !{!"p1 int", !3, i64 0}
!10 = !{!2, !2, i64 0}
!11 = !{!1, !1, i64 0}
!12 = !{!3, !3, i64 0}
!13 = !{!4, !4, i64 0}
!14 = !{!"box", !3, i64 0}
!15 = !{!14, !3, i64 0}
!16 = !{!"pair", !2, i64 0, !2, i64 8}
!17 = !{!16, !2, i64 8}
!31 = !{!0, i64 1, !"omnipotent char"}
!32 = !{!31, i64 8, !"any pointer"}
!33 = !{!31, i64 8, !"box", !32, i64 0, i64 8}
!34 = !{!33, !33, i64 0, i64 8}
!35 = !{!31, i64 8, !"long"}
!36 = !{!35, !35, i64 0, i64 8}

; Input to refcount_tbaa_ir.sh, store design a: an integer store into the heap
; increments what it stores, and decrements what it overwrites unless its !tbaa names a
; non-pointer scalar. The functions named full_* must get both barriers, inc_* only the
; increment (both under --refcount-int-stores), elide_* neither (only the decrement under
; --refcount-int-stores), none_* neither.
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

define void @inc_long(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !10
  ret void
}

define void @inc_long_field(ptr %d, i64 %v) {
  %f = getelementptr i8, ptr %d, i64 8
  store i64 %v, ptr %f, align 8, !tbaa !17
  ret void
}

define void @inc_long_vector(ptr %d, <2 x i64> %v) {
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

; An atomic store is counted whatever its tag (std::atomic<uintptr_t> of a pointer).
define void @full_atomic_long(ptr %d, i64 %v) {
  store atomic i64 %v, ptr %d seq_cst, align 8, !tbaa !10
  ret void
}

; x.store(x.load()) of a std::atomic<T*> is no self-copy: another thread's exchange can
; come between the load and the store.
define void @full_atomic_self_copy(ptr %d) {
  %v = load atomic i64, ptr %d seq_cst, align 8
  store atomic i64 %v, ptr %d seq_cst, align 8
  ret void
}

; A stack slot takes no barrier (volatile: the store is kept).
define void @none_alloca_long(i64 %v) {
  %s = alloca i64
  store volatile i64 %v, ptr %s, align 8, !tbaa !10
  ret void
}

; A word whose known bits fail the handle prefilter takes no increment: bit 63 clear,
; or one of bits 29-31 set.
define void @elide_zext_i32(ptr %d, i32 %x) {
  %v = zext i32 %x to i64
  store i64 %v, ptr %d, align 8, !tbaa !10
  ret void
}

define void @elide_or_bit30(ptr %d, i64 %u) {
  %v = or i64 %u, 1073741824
  store i64 %v, ptr %d, align 8, !tbaa !10
  ret void
}

; Two i32s packed in an i64: bit 63 and bits 29-31 are unknown.
define void @inc_packed_pair(ptr %d, i32 %a, i32 %b) {
  %ha = zext i32 %a to i64
  %hs = shl i64 %ha, 32
  %lb = zext i32 %b to i64
  %v = or i64 %hs, %lb
  store i64 %v, ptr %d, align 8, !tbaa !10
  ret void
}

; The new tag format (-new-struct-path-tbaa) names the struct a whole copy is of: its fields
; may be pointers.
define void @full_new_struct(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !34
  ret void
}

define void @inc_new_long(ptr %d, i64 %v) {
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

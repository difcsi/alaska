; Input to refcount_tbaa_ir.sh: in the pointer store design no integer store takes a
; barrier, whatever its !tbaa (plain_*), but an atomic one that may be of a pointer
; (full_*atomic*); under --refcount-int-stores, in every design,
; each integer store into the heap that can hold a handle takes both, but the increment
; of a word whose known bits fail the handle prefilter (elide_*).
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

define void @plain_untagged(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8
  ret void
}

define void @plain_char(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !11
  ret void
}

define void @plain_any_pointer(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !12
  ret void
}

define void @plain_p1_int(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !13
  ret void
}

; *d = *s of struct box { void *p; }: an i64 copy with the field's pointer tag.
define void @plain_box_field(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !15
  ret void
}

define void @plain_pointer_vector(ptr %d, <2 x i64> %v) {
  store <2 x i64> %v, ptr %d, align 8, !tbaa !12
  ret void
}

; clang stores a pointer atomically as an i64 (__atomic_store_n, std::atomic<T*>).
define void @plain_atomic_long(ptr %d, i64 %v) {
  store atomic i64 %v, ptr %d seq_cst, align 8, !tbaa !10
  ret void
}

define void @full_atomic_self_copy(ptr %d) {
  %v = load atomic i64, ptr %d seq_cst, align 8
  store atomic i64 %v, ptr %d seq_cst, align 8
  ret void
}

; Integer data: loaded as a long, and a sum with it.
define void @plain_atomic_xchg_long(ptr %d, ptr %s) {
  %v = load i64, ptr %s, align 8, !tbaa !10
  %o = atomicrmw xchg ptr %d, i64 %v seq_cst, align 8
  ret void
}

define void @plain_atomic_cas_long(ptr %d) {
  %e = load i64, ptr %d, align 8, !tbaa !10
  %v = add i64 %e, 1
  %o = cmpxchg ptr %d, i64 %e, i64 %v seq_cst seq_cst, align 8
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
define void @plain_packed_pair(ptr %d, i32 %a, i32 %b) {
  %ha = zext i32 %a to i64
  %hs = shl i64 %ha, 32
  %lb = zext i32 %b to i64
  %v = or i64 %hs, %lb
  store i64 %v, ptr %d, align 8, !tbaa !10
  ret void
}

; A stack slot takes no barrier (volatile: the store is kept).
define void @none_alloca_long(i64 %v) {
  %s = alloca i64
  store volatile i64 %v, ptr %s, align 8, !tbaa !10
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

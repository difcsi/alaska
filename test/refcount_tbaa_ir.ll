; Input to refcount_tbaa_ir.sh: a store of a pointer or a vector of pointers into the heap
; takes both barriers whatever its !tbaa, in every store design and under
; --refcount-int-stores, as does an atomic exchange or compare-and-swap that may be of a
; pointer; a store into a stack slot none. The integer stores, which the
; store designs treat each their own way, are in refcount_pointer_ir.ll and in the
; designs' own inputs (test/refcount-*/).
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

define void @full_ptr(ptr %d, ptr %v) {
  store ptr %v, ptr %d, align 8
  ret void
}

; A pointer is counted whatever its tag.
define void @full_ptr_long(ptr %d, ptr %v) {
  store ptr %v, ptr %d, align 8, !tbaa !10
  ret void
}

; The SLP vectoriser's copy of two adjacent pointer fields.
define void @full_ptr_vector(ptr %d, <2 x ptr> %v) {
  store <2 x ptr> %v, ptr %d, align 8, !tbaa !12
  ret void
}

; An atomic store becomes an exchange, and the value it returns is decremented.
define void @full_ptr_atomic(ptr %d, ptr %v) {
  store atomic ptr %v, ptr %d release, align 8
  ret void
}

; x.store(x.load()) of a std::atomic<T*> is no self-copy: another thread's exchange can
; come between the load and the store.
define void @full_ptr_atomic_self_copy(ptr %d) {
  %v = load atomic ptr, ptr %d seq_cst, align 8
  store atomic ptr %v, ptr %d seq_cst, align 8
  ret void
}

; An exchange is counted, and the value it returns is decremented; a compare-and-swap's
; decrement is of the value it replaced, or of the new one if it failed.
define void @full_ptr_atomic_xchg(ptr %d, ptr %v) {
  %o = atomicrmw xchg ptr %d, ptr %v seq_cst, align 8
  ret void
}

define void @full_ptr_atomic_cas(ptr %d, ptr %e, ptr %v) {
  %o = cmpxchg weak ptr %d, ptr %e, ptr %v seq_cst seq_cst, align 8
  ret void
}

; clang writes them as i64.
define void @full_int_atomic_xchg(ptr %d, ptr %p) {
  %v = ptrtoint ptr %p to i64
  %o = atomicrmw xchg ptr %d, i64 %v seq_cst, align 8
  ret void
}

define void @full_int_atomic_cas(ptr %d, ptr %p) {
  %v = ptrtoint ptr %p to i64
  %o = cmpxchg ptr %d, i64 0, i64 %v seq_cst seq_cst, align 8
  ret void
}

; A pointer and a count in 16 bytes.
define void @full_pair_atomic_cas(ptr %d, i128 %e, ptr %p) {
  %w = ptrtoint ptr %p to i64
  %v = zext i64 %w to i128
  %o = cmpxchg ptr %d, i128 %e, i128 %v seq_cst seq_cst, align 16
  ret void
}

define void @none_atomic_add(ptr %d, i64 %v) {
  %o = atomicrmw add ptr %d, i64 %v seq_cst, align 8
  ret void
}

; A stack slot takes no barrier (volatile: the store is kept).
define void @none_alloca_ptr(ptr %v) {
  %s = alloca ptr
  store volatile ptr %v, ptr %s, align 8, !tbaa !12
  ret void
}

!0 = !{!"Simple C/C++ TBAA"}
!1 = !{!"omnipotent char", !0, i64 0}
!2 = !{!"long", !1, i64 0}
!3 = !{!"any pointer", !1, i64 0}
!10 = !{!2, !2, i64 0}
!12 = !{!3, !3, i64 0}

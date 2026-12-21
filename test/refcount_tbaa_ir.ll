; Input to refcount_tbaa_ir.sh: a store of a pointer or a vector of pointers into the heap
; takes both barriers whatever its !tbaa, in every store design and under
; --refcount-int-stores; a store into a stack slot none. The integer stores, which the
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

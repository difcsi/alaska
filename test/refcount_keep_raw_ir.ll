; Keep-raw on refcount builds (refcount_keep_raw_ir.sh): a region stays on libc (keep_*)
; only if every store into it is of a value whose words provably fail the handle
; prefilter, whether its barrier is full or increment-only ("long" tag); otherwise it
; becomes a handle allocation (halloc_*), as does one merged with another pointer by a
; phi or select, or passed to a callee with a full barrier. A kept region takes no
; barrier, also through a merge of its own.

define void @keep_long_small(i64 %n, i64 %x) {
entry:
  %p = call ptr @malloc(i64 %n)
  %v = and i64 %x, 255
  store volatile i64 %v, ptr %p, align 8, !tbaa !4
  call void @free(ptr %p)
  ret void
}

define void @keep_null(i64 %n) {
entry:
  %p = call ptr @malloc(i64 %n)
  store volatile ptr null, ptr %p, align 8, !tbaa !6
  call void @free(ptr %p)
  ret void
}

define void @keep_select_self(i64 %n, i1 %c) {
entry:
  %p = call ptr @malloc(i64 %n)
  %a = getelementptr i8, ptr %p, i64 8
  %q = select i1 %c, ptr %p, ptr %a
  store volatile ptr null, ptr %q, align 8, !tbaa !6
  call void @free(ptr %p)
  ret void
}

define void @halloc_select_heap(i64 %n, i1 %c, ptr %heap) {
entry:
  %p = call ptr @malloc(i64 %n)
  %q = select i1 %c, ptr %p, ptr %heap
  store volatile ptr null, ptr %q, align 8, !tbaa !6
  call void @free(ptr %p)
  ret void
}

define void @halloc_phi_heap(i64 %n, i1 %c, ptr %heap) {
entry:
  %p = call ptr @malloc(i64 %n)
  br i1 %c, label %a, label %b
a:
  br label %b
b:
  %q = phi ptr [ %p, %entry ], [ %heap, %a ]
  store volatile ptr null, ptr %q, align 8, !tbaa !6
  call void @free(ptr %p)
  ret void
}

define void @halloc_callee_null(i64 %n) {
entry:
  %p = call ptr @malloc(i64 %n)
  call void @clr(ptr %p)
  call void @free(ptr %p)
  ret void
}

; Stores only a null, but with a full barrier, whose dec would read libc's leftover word.
define internal void @clr(ptr %p) noinline {
entry:
  store volatile ptr null, ptr %p, align 8, !tbaa !6
  ret void
}

define void @halloc_long_any(i64 %n, i64 %x) {
entry:
  %p = call ptr @malloc(i64 %n)
  store volatile i64 %x, ptr %p, align 8, !tbaa !4
  call void @free(ptr %p)
  ret void
}

define void @halloc_ptr_any(i64 %n, ptr %x) {
entry:
  %p = call ptr @malloc(i64 %n)
  store volatile ptr %x, ptr %p, align 8, !tbaa !6
  call void @free(ptr %p)
  ret void
}

declare ptr @malloc(i64)
declare void @free(ptr)

!1 = !{!"Simple C/C++ TBAA"}
!2 = !{!"omnipotent char", !1, i64 0}
!3 = !{!"long", !2, i64 0}
!4 = !{!3, !3, i64 0}
!5 = !{!"any pointer", !2, i64 0}
!6 = !{!5, !5, i64 0}

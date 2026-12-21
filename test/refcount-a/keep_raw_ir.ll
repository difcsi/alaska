; Keep-raw (refcount_keep_raw_ir.sh), store design a: a "long" store increments what it
; stores, so one whose value may be a handle keeps its region off libc.

define void @halloc_long_any(i64 %n, i64 %x) {
entry:
  %p = call ptr @malloc(i64 %n)
  store volatile i64 %x, ptr %p, align 8, !tbaa !4
  call void @free(ptr %p)
  ret void
}

declare ptr @malloc(i64)
declare void @free(ptr)

!1 = !{!"Simple C/C++ TBAA"}
!2 = !{!"omnipotent char", !1, i64 0}
!3 = !{!"long", !2, i64 0}
!4 = !{!3, !3, i64 0}

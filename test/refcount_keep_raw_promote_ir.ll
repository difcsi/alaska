; Keep-raw under stack promotion (refcount_keep_raw_ir.sh, ALASKA_STACK_PROMOTE=1): the
; address of a stack object may become a handle, so a region it is stored into takes part in
; refcounting (one halloc for it, one for the object).

define void @halloc2_stack_address(i64 %n) {
entry:
  %x = alloca i64, align 8
  %p = call ptr @malloc(i64 %n)
  store volatile ptr %x, ptr %p, align 8, !tbaa !6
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

declare ptr @malloc(i64)
declare void @free(ptr)

!1 = !{!"Simple C/C++ TBAA"}
!2 = !{!"omnipotent char", !1, i64 0}
!5 = !{!"any pointer", !2, i64 0}
!6 = !{!5, !5, i64 0}

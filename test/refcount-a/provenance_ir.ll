; Input to refcount_tbaa_ir.sh, store design a: an untagged or char-tagged integer store
; into the heap does not decrement what it overwrites if its value is built only from
; integers narrower than 64 bits, loads tagged as a non-pointer scalar, and constants that
; cannot be handles. The functions named full_* must get both barriers, inc_* only the
; increment, elide_* (whose words also fail the handle prefilter) neither; under
; --refcount-int-stores every one decrements.
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

; A pair of int packed into an i64 (GAP's EdgePair<int, int>).
define void @inc_packed_pair(ptr %d, i32 %a, i32 %b) {
  %hi = zext i32 %a to i64
  %sh = shl i64 %hi, 32
  %lo = zext i32 %b to i64
  %v = or i64 %sh, %lo
  store i64 %v, ptr %d, align 8
  ret void
}

define void @inc_packed_pair_char(ptr %d, i32 %a, i32 %b) {
  %hi = zext i32 %a to i64
  %sh = shl i64 %hi, 32
  %lo = sext i32 %b to i64
  %v = or i64 %sh, %lo
  store i64 %v, ptr %d, align 8, !tbaa !11
  ret void
}

define void @elide_packed_vector(ptr %d, i32 %a, i32 %b) {
  %x = zext i32 %a to i64
  %y = zext i32 %b to i64
  %p = insertelement <2 x i64> undef, i64 %x, i64 0
  %v = insertelement <2 x i64> %p, i64 %y, i64 1
  store <2 x i64> %v, ptr %d, align 8
  ret void
}

; Narrow lanes inserted into a vector.
define void @inc_int_lanes(ptr %d, i32 %a, i32 %b) {
  %p = insertelement <4 x i32> undef, i32 %a, i64 1
  %v = insertelement <4 x i32> %p, i32 %b, i64 3
  store <4 x i32> %v, ptr %d, align 8
  ret void
}

; A value loaded with a "long" tag, stored untagged.
define void @inc_long_load(ptr %d, ptr %s) {
  %l = load i64, ptr %s, align 8, !tbaa !10
  %v = add i64 %l, 1
  store i64 %v, ptr %d, align 8
  ret void
}

define void @elide_constants(ptr %d, i1 %c) {
  %v = select i1 %c, i64 5, i64 0
  store i64 %v, ptr %d, align 8
  ret void
}

; A constant with the top bit set but bit 30 set too fails the handle prefilter.
define void @inc_prefilter_constant(ptr %d, i1 %c) {
  %v = select i1 %c, i64 -9223372035781033984, i64 5
  store i64 %v, ptr %d, align 8
  ret void
}

; A phi cycle: decided by its other inputs.
define void @inc_loop(ptr %d, i32 %a, i64 %n) {
entry:
  %x = zext i32 %a to i64
  br label %loop
loop:
  %v = phi i64 [ %x, %entry ], [ %next, %loop ]
  %i = phi i64 [ 0, %entry ], [ %j, %loop ]
  store i64 %v, ptr %d, align 8
  %next = add i64 %v, 3
  %j = add i64 %i, 1
  %done = icmp eq i64 %j, %n
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; An untagged i64 copy can copy a handle.
define void @full_copy(ptr %d, ptr %s) {
  %v = load i64, ptr %s, align 8
  store i64 %v, ptr %d, align 8
  ret void
}

define void @full_char_load(ptr %d, ptr %s) {
  %v = load i64, ptr %s, align 8, !tbaa !11
  store i64 %v, ptr %d, align 8
  ret void
}

; So can a vector of narrow lanes.
define void @full_narrow_lane_copy(ptr %d, ptr %s) {
  %v = load <4 x i32>, ptr %s, align 8
  store <4 x i32> %v, ptr %d, align 8
  ret void
}

define void @full_ptrtoint(ptr %d, ptr %p) {
  %v = ptrtoint ptr %p to i64
  store i64 %v, ptr %d, align 8
  ret void
}

; A constant that passes the handle prefilter can be a handle.
define void @full_handle_constant(ptr %d, i1 %c) {
  %v = select i1 %c, i64 -9223372036854710000, i64 5
  store i64 %v, ptr %d, align 8
  ret void
}

define void @full_select_mixed(ptr %d, ptr %s, i32 %a, i1 %c) {
  %x = zext i32 %a to i64
  %l = load i64, ptr %s, align 8
  %v = select i1 %c, i64 %x, i64 %l
  store i64 %v, ptr %d, align 8
  ret void
}

define void @full_phi_mixed(ptr %d, ptr %s, i32 %a, i1 %c) {
entry:
  br i1 %c, label %narrow, label %wide
narrow:
  %x = zext i32 %a to i64
  br label %join
wide:
  %l = load i64, ptr %s, align 8
  br label %join
join:
  %v = phi i64 [ %x, %narrow ], [ %l, %wide ]
  store i64 %v, ptr %d, align 8
  ret void
}

; The rule is for untagged and char stores: a pointer tag takes both barriers.
define void @full_any_pointer_packed(ptr %d, i32 %a, i32 %b) {
  %hi = zext i32 %a to i64
  %sh = shl i64 %hi, 32
  %lo = zext i32 %b to i64
  %v = or i64 %sh, %lo
  store i64 %v, ptr %d, align 8, !tbaa !12
  ret void
}

!0 = !{!"Simple C/C++ TBAA"}
!1 = !{!"omnipotent char", !0, i64 0}
!2 = !{!"long", !1, i64 0}
!3 = !{!"any pointer", !1, i64 0}
!10 = !{!2, !2, i64 0}
!11 = !{!1, !1, i64 0}
!12 = !{!3, !3, i64 0}

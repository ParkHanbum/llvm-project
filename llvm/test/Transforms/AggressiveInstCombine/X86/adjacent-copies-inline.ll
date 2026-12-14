; RUN: opt -S -mtriple=x86_64 -mcpu=x86-64 \
; RUN:   -passes='function(aggressive-instcombine),cgscc(inline),function(early-cse<memssa>)' \
; RUN:   < %s | FileCheck %s
;
; Once the copy is inlined, both the source and destination slots can be
; forwarded. Widening the pointer loads early hides the callee from EarlyCSE.

declare void @target()

define void @copy_and_call(ptr noalias %dst, ptr %src) alwaysinline {
  %s1 = getelementptr inbounds ptr, ptr %src, i64 1
  %d1 = getelementptr inbounds ptr, ptr %dst, i64 1
  %a = load ptr, ptr %src, align 8
  store ptr %a, ptr %dst, align 8
  %b = load ptr, ptr %s1, align 8
  store ptr %b, ptr %d1, align 8
  %callee = load ptr, ptr %dst, align 8
  call void %callee()
  ret void
}

define void @caller(ptr %dst) {
; CHECK-LABEL: define void @caller(
; CHECK:       call void @target()
  %src = alloca [2 x ptr], align 8
  %s1 = getelementptr inbounds ptr, ptr %src, i64 1
  store ptr @target, ptr %src, align 8
  store ptr null, ptr %s1, align 8
  call void @copy_and_call(ptr %dst, ptr %src)
  ret void
}

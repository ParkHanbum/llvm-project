; RUN: opt -S -passes=verify -mtriple=x86_64 -mcpu=x86-64 < %s -o %t.before
; RUN: opt -S -passes=aggressive-instcombine -mtriple=x86_64 -mcpu=x86-64 < %s -o %t.after
; RUN: diff %t.before %t.after
; RUN: %if asserts %{ opt -passes=aggressive-instcombine -mtriple=x86_64 -mcpu=x86-64 \
; RUN:   -disable-output -stats -stats-json < %s 2>&1 | FileCheck %s --check-prefix=STATS %}

; STATS-DAG: "aggressive-instcombine.NumCopyCandidates": 6{{(,|$)}}
; STATS-DAG: "aggressive-instcombine.NumCopyMayAlias": 2{{(,|$)}}
; STATS-DAG: "aggressive-instcombine.NumCopyNonAdjacent": 1{{(,|$)}}
; STATS-DAG: "aggressive-instcombine.NumCopyOffsetMismatch": 2{{(,|$)}}
; STATS-DAG: "aggressive-instcombine.NumCopyUnsupportedMetadata": 1{{(,|$)}}

; Neither widening nor scalar reordering is expected in these cases.

target datalayout = "e-p:64:64-p1:64:64-p2:32:32-i64:64-ni:1"

declare void @barrier() nounwind willreturn memory(none)

define void @may_alias(ptr %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

; Metadata alone must not establish independence for motion.
define void @aa_tags_only(ptr %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8, !alias.scope !0
  %b = load i64, ptr %s1, align 8, !noalias !0
  store i64 %b, ptr %d1, align 8
  ret void
}

define i64 @shared_load(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret i64 %a
}

define i64 @shared_second_load(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret i64 %b
}

define void @shifted_source(ptr noalias %dst, ptr %src) {
  %s0 = getelementptr inbounds i8, ptr %src, i64 8
  %s1 = getelementptr inbounds i8, ptr %src, i64 16
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %s0, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

define void @shifted_destination(ptr noalias %dst, ptr %src) {
  %d0 = getelementptr inbounds i8, ptr %dst, i64 8
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 16
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %d0, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

define void @non_inbounds(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

define i64 @intervening_read(ptr noalias %dst, ptr %src, ptr noalias %other) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %c = load i64, ptr %other, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret i64 %c
}

define void @intervening_call(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  call void @barrier()
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

define void @volatile_store(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store volatile i64 %b, ptr %d1, align 8
  ret void
}

define void @atomic_pointer_store(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds ptr, ptr %src, i64 1
  %d1 = getelementptr inbounds ptr, ptr %dst, i64 1
  %a = load ptr, ptr %src, align 8
  store ptr %a, ptr %dst, align 8
  %b = load ptr, ptr %s1, align 8
  store atomic ptr %b, ptr %d1 unordered, align 8
  ret void
}

define void @atomic_load(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load atomic i64, ptr %src unordered, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

define void @nontemporal(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8, !nontemporal !3
  ret void
}

define void @nonintegral_pointer(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load ptr addrspace(1), ptr %src, align 8
  store ptr addrspace(1) %a, ptr %dst, align 8
  %b = load ptr addrspace(1), ptr %s1, align 8
  store ptr addrspace(1) %b, ptr %d1, align 8
  ret void
}

define void @narrow_pointer(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load ptr addrspace(2), ptr %src, align 8
  store ptr addrspace(2) %a, ptr %dst, align 8
  %b = load ptr addrspace(2), ptr %s1, align 8
  store ptr addrspace(2) %b, ptr %d1, align 8
  ret void
}

define void @optsize(ptr noalias %dst, ptr %src) optsize {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

define void @no_implicit_float(ptr noalias %dst, ptr %src) noimplicitfloat {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  store i64 %a, ptr %dst, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

define void @already_grouped(ptr noalias %dst, ptr %src) {
  %s1 = getelementptr inbounds i8, ptr %src, i64 8
  %d1 = getelementptr inbounds i8, ptr %dst, i64 8
  %a = load i64, ptr %src, align 8
  %b = load i64, ptr %s1, align 8
  store i64 %a, ptr %dst, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

; Individual load or store pairs are outside the copy transform.
define i64 @just_loads(ptr %src) {
  %s1 = getelementptr inbounds i64, ptr %src, i64 1
  %a = load i64, ptr %src, align 8
  %b = load i64, ptr %s1, align 8
  %sum = add i64 %a, %b
  ret i64 %sum
}

define void @just_stores(ptr %dst, i64 %a, i64 %b) {
  %d1 = getelementptr inbounds i64, ptr %dst, i64 1
  store i64 %a, ptr %dst, align 8
  store i64 %b, ptr %d1, align 8
  ret void
}

!0 = !{!1}
!1 = distinct !{!1, !2}
!2 = distinct !{!2}
!3 = !{i32 1}

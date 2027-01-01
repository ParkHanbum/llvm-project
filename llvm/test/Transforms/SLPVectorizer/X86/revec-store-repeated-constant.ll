; RUN: opt -mtriple=x86_64-- -mcpu=x86-64-v2 -passes=slp-vectorizer -slp-revec \
; RUN:     -slp-max-reg-size=512 -verify-each -pass-remarks=slp-vectorizer -disable-output < %s 2>&1 | FileCheck %s

; Each original vector costs one load and two stores. The combined vector
; costs one load and four stores, so the saving is 6 - 5 = 1.
; CHECK: Stores SLP vectorized with cost -1
define void @revec_repeated_pairs(ptr %p) {
  store <4 x i64> <i64 13, i64 0, i64 13, i64 0>, ptr %p, align 8
  %p1 = getelementptr <4 x i64>, ptr %p, i64 1
  store <4 x i64> <i64 13, i64 0, i64 13, i64 0>, ptr %p1, align 8
  ret void
}

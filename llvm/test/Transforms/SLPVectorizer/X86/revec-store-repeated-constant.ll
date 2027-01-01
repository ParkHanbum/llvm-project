; RUN: opt -mtriple=x86_64-- -mcpu=x86-64-v2 -passes=slp-vectorizer -slp-revec \
; RUN:     -slp-max-reg-size=512 -verify-each -pass-remarks=slp-vectorizer -disable-output < %s 2>&1 | FileCheck %s

; FIXME: Each original vector is charged for two loads and two stores.
; The combined vector is charged for one load and four stores.
; CHECK: Stores SLP vectorized with cost -3
define void @revec_repeated_pairs(ptr %p) {
  store <4 x i64> <i64 13, i64 0, i64 13, i64 0>, ptr %p, align 8
  %p1 = getelementptr <4 x i64>, ptr %p, i64 1
  store <4 x i64> <i64 13, i64 0, i64 13, i64 0>, ptr %p1, align 8
  ret void
}

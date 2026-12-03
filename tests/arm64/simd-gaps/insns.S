// Instruction table for insns.c: every entry runs on v0 (destination and
// accumulator), v1 and v2, then returns. FP entries ("F") also run under
// non-default FPCR settings. Entries are listed with their name, so native
// and guest output can be compared line by line.
    .section .rodata.simdgap_names, "a"
    .globl simdgap_names
simdgap_names:
    .section .data.rel.ro.simdgap_table, "aw"
    .balign 8
    .globl simdgap_table
simdgap_table:
    .text

// T kind, instruction text. Kind 0: integer; 1: FP, also run under other
// FPCR settings; 2: compare the result but not FPSR (gadgets that leave the
// FP exception flags alone).
.macro T kind, insn:vararg
    .text
    .balign 4
0:  \insn
    ret
    .section .data.rel.ro.simdgap_table, "aw"
    .quad 0b
    .quad \kind
    .section .rodata.simdgap_names, "a"
    .asciz "\insn"
    .text
.endm

// TM kind, "insn", "insn", "insn": a three-instruction entry
.macro TM kind, a, b, c
    .text
    .balign 4
0:  \a
    \b
    \c
    ret
    .section .data.rel.ro.simdgap_table, "aw"
    .quad 0b
    .quad \kind
    .section .rodata.simdgap_names, "a"
    .asciz "\a; \b; \c"
    .text
.endm

.macro V2 op            // all vector arrangements, two registers
    T 0, \op v0.8b, v1.8b
    T 0, \op v0.16b, v1.16b
    T 0, \op v0.4h, v1.4h
    T 0, \op v0.8h, v1.8h
    T 0, \op v0.2s, v1.2s
    T 0, \op v0.4s, v1.4s
    T 0, \op v0.2d, v1.2d
.endm
.macro S2 op            // scalar B, H, S, D
    T 0, \op b0, b1
    T 0, \op h0, h1
    T 0, \op s0, s1
    T 0, \op d0, d1
.endm
.macro S3 op
    T 0, \op b0, b1, b2
    T 0, \op h0, h1, h2
    T 0, \op s0, s1, s2
    T 0, \op d0, d1, d2
.endm
.macro F2 op
    T 1, \op s0, s1
    T 1, \op d0, d1
.endm
.macro F3 op
    T 1, \op s0, s1, s2
    T 1, \op d0, d1, d2
.endm
.macro VSHL op          // saturating shift left by immediate, edge shifts
    .irp k, 0, 1, 5, 7
    T 0, \op v0.8b, v1.8b, #\k
    T 0, \op v0.16b, v1.16b, #\k
    T 0, \op b0, b1, #\k
    .endr
    .irp k, 0, 1, 9, 15
    T 0, \op v0.4h, v1.4h, #\k
    T 0, \op v0.8h, v1.8h, #\k
    T 0, \op h0, h1, #\k
    .endr
    .irp k, 0, 1, 17, 31
    T 0, \op v0.2s, v1.2s, #\k
    T 0, \op v0.4s, v1.4s, #\k
    T 0, \op s0, s1, #\k
    .endr
    .irp k, 0, 1, 33, 63
    T 0, \op v0.2d, v1.2d, #\k
    T 0, \op d0, d1, #\k
    .endr
.endm
.macro SNARROW op       // scalar saturating shift right narrow
    .irp k, 1, 3, 8
    T 0, \op b0, h1, #\k
    .endr
    .irp k, 1, 9, 16
    T 0, \op h0, s1, #\k
    .endr
    .irp k, 1, 17, 32
    T 0, \op s0, d1, #\k
    .endr
.endm
.macro QDML op
    T 0, \op s0, h1, h2
    T 0, \op d0, s1, s2
    T 0, \op v0.4s, v1.4h, v2.4h
    T 0, \op\()2 v0.4s, v1.8h, v2.8h
    T 0, \op v0.2d, v1.2s, v2.2s
    T 0, \op\()2 v0.2d, v1.4s, v2.4s
    .irp k, 0, 3, 7
    T 0, \op s0, h1, v2.h[\k]
    .endr
    .irp k, 0, 3
    T 0, \op d0, s1, v2.s[\k]
    .endr
    T 0, \op s0, h1, v15.h[5]
.endm

// Two-register miscellaneous
V2 sqabs
V2 sqneg
V2 suqadd
V2 usqadd
S2 sqabs
S2 sqneg
S2 suqadd
S2 usqadd
T 0, urecpe v0.2s, v1.2s
T 0, urecpe v0.4s, v1.4s
T 0, ursqrte v0.2s, v1.2s
T 0, ursqrte v0.4s, v1.4s
.irp op, sqxtn, uqxtn, sqxtun
T 0, \op b0, h1
T 0, \op h0, s1
T 0, \op s0, d1
.endr
.irp op, fcvtns, fcvtnu, fcvtms, fcvtmu, fcvtps, fcvtpu, fcvtas, fcvtau, frecpe, frsqrte, frecpx
F2 \op
.endr
T 1, fcvtxn s0, d1

// Three-same, scalar
S3 sqshl
S3 uqshl
S3 sqrshl
S3 uqrshl
T 0, srshl d0, d1, d2
T 0, urshl d0, d1, d2
T 0, cmtst d0, d1, d2
T 0, sqdmulh h0, h1, h2
T 0, sqdmulh s0, s1, s2
T 0, sqrdmulh h0, h1, h2
T 0, sqrdmulh s0, s1, s2
.irp op, fmulx, fcmeq, fcmge, fcmgt, facge, facgt, frecps, frsqrts
F3 \op
.endr
.irp op, fmaxnmp, fminnmp
T 1, \op v0.2s, v1.2s, v2.2s
T 1, \op v0.4s, v1.4s, v2.4s
T 1, \op v0.2d, v1.2d, v2.2d
.endr

// Saturating doubling multiplies (three-different and by element)
QDML sqdmull
QDML sqdmlal
QDML sqdmlsl
.irp op, sqdmulh, sqrdmulh
.irp k, 0, 7
T 0, \op h0, h1, v2.h[\k]
.endr
.irp k, 0, 3
T 0, \op s0, s1, v2.s[\k]
.endr
.endr
.irp k, 0, 1
T 1, fmulx s0, s1, v2.s[\k]
T 1, fmulx v0.2s, v1.2s, v2.s[\k]
T 1, fmulx v0.4s, v1.4s, v2.s[\k]
T 1, fmulx d0, d1, v2.d[\k]
T 1, fmulx v0.2d, v1.2d, v2.d[\k]
.endr
T 1, fmulx v0.4s, v1.4s, v31.s[3]

// Shift by immediate
VSHL sqshl
VSHL uqshl
VSHL sqshlu
.irp op, sqshrn, sqrshrn, uqshrn, uqrshrn, sqshrun, sqrshrun
SNARROW \op
.endr
.irp k, 0, 1, 31, 63
T 0, sli d0, d1, #\k
.endr
.irp op, sri, srshr, urshr, srsra, ursra, sshr, ushr, ssra, usra
.irp k, 1, 2, 32, 63, 64
T 0, \op d0, d1, #\k
.endr
.endr
// Vector shifts at the lane width and the 64-bit forms
.irp op, sshr, ushr, ssra, usra, sri
T 0, \op v0.8b, v1.8b, #8
T 0, \op v0.16b, v1.16b, #3
T 0, \op v0.4h, v1.4h, #16
T 0, \op v0.8h, v1.8h, #5
T 0, \op v0.2s, v1.2s, #32
T 0, \op v0.4s, v1.4s, #32
T 0, \op v0.4s, v1.4s, #7
T 0, \op v0.2d, v1.2d, #64
T 0, \op v0.2d, v1.2d, #13
.endr
.irp k, 0, 7
T 0, sli v0.8b, v1.8b, #\k
T 0, sli v0.16b, v1.16b, #\k
.endr
T 0, sli v0.4h, v1.4h, #15
T 0, sli v0.2s, v1.2s, #31
T 0, sli v0.4s, v1.4s, #1
T 0, sli v0.2d, v1.2d, #63

// Decoder and conversion fixes
T 0, rbit v0.8b, v1.8b
T 0, rbit v0.16b, v1.16b
T 0, not v0.16b, v1.16b
// FMSUB/FNMSUB with Rm=8, Ra=9 used to decode as SSHLL
TM 2, "fmov d8, d2", "fmov d9, d0", "fmsub s0, s1, s8, s9"
TM 2, "fmov d8, d2", "fmov d9, d0", "fnmsub d0, d1, d8, d9"
T 2, fcvt h0, s1
T 2, fcvt h0, d1
TM 2, "mov x9, #-1", "fcvtzs w9, s1", "fmov d0, x9"
TM 2, "mov x9, #-1", "fcvtzs w9, d1", "fmov d0, x9"
TM 2, "mov x9, #-1", "fcvtzs w9, d1, #4", "fmov d0, x9"
TM 2, "mov x9, #-1", "fcvtzs w9, s1, #31", "fmov d0, x9"

    .section .data.rel.ro.simdgap_table, "aw"
    .quad 0
    .quad 0
    .text

// void run_stub(void *stub, const void *in, void *out) for sweep.c.
// in: v0..v31 (512 bytes), x17, x16, nzcv; out: q16, x16, fpsr, nzcv.
.text
.globl run_stub
run_stub:
    stp x29, x30, [sp, #-128]!
    stp d8, d9, [sp, #16]
    stp d10, d11, [sp, #32]
    stp d12, d13, [sp, #48]
    stp d14, d15, [sp, #64]
    stp x2, x19, [sp, #80]
    mov x9, x0
    ldp q0, q1, [x1, #0]
    ldp q2, q3, [x1, #32]
    ldp q4, q5, [x1, #64]
    ldp q6, q7, [x1, #96]
    ldp q8, q9, [x1, #128]
    ldp q10, q11, [x1, #160]
    ldp q12, q13, [x1, #192]
    ldp q14, q15, [x1, #224]
    ldp q16, q17, [x1, #256]
    ldp q18, q19, [x1, #288]
    ldp q20, q21, [x1, #320]
    ldp q22, q23, [x1, #352]
    ldp q24, q25, [x1, #384]
    ldp q26, q27, [x1, #416]
    ldp q28, q29, [x1, #448]
    ldp q30, q31, [x1, #480]
    add x11, x1, #512
    ldp x17, x16, [x11]
    ldr x10, [x11, #16]
    msr nzcv, x10
    msr fpsr, xzr
    blr x9
    ldr x2, [sp, #80]
    str q16, [x2]
    str x16, [x2, #16]
    mrs x10, fpsr
    str x10, [x2, #24]
    mrs x10, nzcv
    str x10, [x2, #32]
    ldp d8, d9, [sp, #16]
    ldp d10, d11, [sp, #32]
    ldp d12, d13, [sp, #48]
    ldp d14, d15, [sp, #64]
    ldr x19, [sp, #88]
    ldp x29, x30, [sp], #128
    ret

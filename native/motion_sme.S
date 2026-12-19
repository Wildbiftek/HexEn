// Isolated ARM64 Windows benchmark only. One batch, FP32 NCHW pointwise
// convolution. x0=input x1=weights[K,C] x2=out x3=pixels x4=K x5=C.
// Channel blocks and spatial blocks are 16 lanes at SVL 512.
.arch armv9-a+sme
.text
.p2align 4
.globl hexen_pointwise_sme
hexen_pointwise_sme:
    rdsvl x6, #1
    cmp x6, #64
    b.ne 9f
    stp d8,d9,[sp,#-64]!
    stp d10,d11,[sp,#16]
    stp d12,d13,[sp,#32]
    stp d14,d15,[sp,#48]
    smstart
    ptrue p0.s
    lsl x3,x3,#2
    lsl x5,x5,#2
    mov x6,#0
1:
    mov x7,#0
2:
    zero {za}
    add x8,x0,x7
    add x9,x1,x6
    mov x10,x4
3:
    ld1w {z0.s},p0/z,[x9]
    ld1w {z1.s},p0/z,[x8]
    add x9,x9,x5
    add x8,x8,x3
    fmopa za0.s,p0/m,p0/m,z0.s,z1.s
    subs x10,x10,#1
    b.ne 3b
    add x11,x2,x7
    mov w12,#0
4:
    st1w {za0h.s[w12,0]},p0,[x11]
    add x11,x11,x3
    add w12,w12,#1
    cmp w12,#16
    b.ne 4b
    add x7,x7,#64
    cmp x7,x3
    b.lo 2b
    add x2,x2,x3,lsl #4
    add x6,x6,#64
    cmp x6,x5
    b.lo 1b
    smstop
    ldp d10,d11,[sp,#16]
    ldp d12,d13,[sp,#32]
    ldp d14,d15,[sp,#48]
    ldp d8,d9,[sp],#64
    mov w0,#1
    ret
9:
    mov w0,#0
    ret

// NeuFlow cost volume. A and B are packed [N/32,128,32], output [rows,N].
// x0=A x1=B x2=C x3=rows x4=N. Both dimensions are positive multiples of 32.
// Four independent accumulators reuse every loaded lane across two tiles.
.p2align 4
.globl hexen_corr_sme
hexen_corr_sme:
    rdsvl x6, #1
    cmp x6, #64
    b.ne 9f
    stp d8,d9,[sp,#-64]!
    stp d10,d11,[sp,#16]
    stp d12,d13,[sp,#32]
    stp d14,d15,[sp,#48]
    smstart
    ptrue p0.s
    lsl x4,x4,#2
1:
    mov x5,x1
    mov x6,#0
2:
    zero {za}
    mov x7,x0
    mov x8,#128
3:
    ld1w {z0.s},p0/z,[x7]
    ld1w {z1.s},p0/z,[x7,#1,mul vl]
    ld1w {z2.s},p0/z,[x5]
    ld1w {z3.s},p0/z,[x5,#1,mul vl]
    fmopa za0.s,p0/m,p0/m,z0.s,z2.s
    fmopa za1.s,p0/m,p0/m,z0.s,z3.s
    fmopa za2.s,p0/m,p0/m,z1.s,z2.s
    fmopa za3.s,p0/m,p0/m,z1.s,z3.s
    add x7,x7,#128
    add x5,x5,#128
    subs x8,x8,#1
    b.ne 3b
    add x9,x2,x6
    add x10,x9,x4,lsl #4
    mov w12,#0
4:
    st1w {za0h.s[w12,0]},p0,[x9]
    st1w {za2h.s[w12,0]},p0,[x10]
    add x11,x9,#64
    add x13,x10,#64
    st1w {za1h.s[w12,0]},p0,[x11]
    st1w {za3h.s[w12,0]},p0,[x13]
    add x9,x9,x4
    add x10,x10,x4
    add w12,w12,#1
    cmp w12,#16
    b.ne 4b
    add x6,x6,#128
    cmp x6,x4
    b.lo 2b
    mov x0,x7
    add x2,x2,x4,lsl #5
    subs x3,x3,#32
    b.ne 1b
    smstop
    ldp d10,d11,[sp,#16]
    ldp d12,d13,[sp,#32]
    ldp d14,d15,[sp,#48]
    ldp d8,d9,[sp],#64
    mov w0,#1
    ret
9:
    mov w0,#0
    ret

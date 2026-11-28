// Exception vectors for the i.MX8MN A53 at EL1 (from target/stm32mp2_ca35/boot/vectors.S, with the
// IRQ path changed for the GICv3 CPU interface).
#include "macros_el.S"

// Tags used in dump to tell us what kind of exception happened
.equ CUR_EL_SYNC_SP0, 1
.equ CUR_EL_SERR_SP0, 2
.equ CUR_EL_SYNC_SPX, 3
.equ CUR_EL_SERR_SPX, 4
.equ LOWER_EL_SYNC, 5
.equ LOWER_EL_SERR, 6
.equ LOWER_EL_A32_SYNC, 7
.equ LOWER_EL_A32_SERR, 8
.equ CUR_EL_FIQ_SPX, 9

// Override this function by adding esr_decode.cc to the build
.global print_esr_description
.weak   print_esr_description
.type   print_esr_description, @function
print_esr_description:
    ret

// Each vector entry is limited to 128 bytes, so it only records the exception
// type and branches (not bl: x30 must survive) to the shared dump routine below.
.macro handle_exception exc_type
    mov     x21, #(\exc_type)
    b       exception_dump
.endm


.section .vector_table
    .align 11
    .global vectors
vectors:
    // Current EL with SP0
    .balign 128
    handle_exception CUR_EL_SYNC_SP0
    .balign 128
    b       unhandled_int
    .balign 128
    b       unhandled_int
    .balign 128
    handle_exception CUR_EL_SERR_SP0

    // Current EL with SPx
    .balign 128
    handle_exception CUR_EL_SYNC_SPX
    .balign 128
    b       handle_irq
    .balign 128
    handle_exception CUR_EL_FIQ_SPX
    .balign 128
    handle_exception CUR_EL_SERR_SPX

    // Lower EL using AArch64
    .balign 128
    handle_exception LOWER_EL_SYNC
    .balign 128
    b       unhandled_int
    .balign 128
    b       unhandled_int
    .balign 128
    handle_exception LOWER_EL_SERR

    // Lower EL using AArch32
    .balign 128
    handle_exception LOWER_EL_A32_SYNC
    .balign 128
    b       unhandled_int
    .balign 128
    b       unhandled_int
    .balign 128
    handle_exception LOWER_EL_A32_SERR

// Must save corruptible registers and non-corruptible registers expected to be
// used, x0 and lr expected to be already saved on the stack
.macro push_interrupt_context
// Push x0-x21, lr on to the stack, need 19-21 because they're modified without
// obeying PCS
    stp     x0,     lr,     [sp, #-0x10]!   // Do we use lr?
    stp     x0,     x1,     [sp, #-0x10]!
    stp     x2,     x3,     [sp, #-0x10]!
    stp     x4,     x5,     [sp, #-0x10]!
    stp     x6,     x7,     [sp, #-0x10]!
    stp     x8,     x9,     [sp, #-0x10]!
    stp     x10,    x11,    [sp, #-0x10]!
    stp     x12,    x13,    [sp, #-0x10]!
    stp     x14,    x15,    [sp, #-0x10]!
    stp     x16,    x17,    [sp, #-0x10]!
    stp     x18,    x19,    [sp, #-0x10]!
    stp     x20,    x21,    [sp, #-0x10]!
// Push q0-q31 on to the stack, need everything because parts of every register
// are volatile/corruptible
    stp     q0,     q1,     [sp, #-0x20]!
    stp     q2,     q3,     [sp, #-0x20]!
    stp     q4,     q5,     [sp, #-0x20]!
    stp     q6,     q7,     [sp, #-0x20]!
    stp     q8,     q9,     [sp, #-0x20]!
    stp     q10,    q11,    [sp, #-0x20]!
    stp     q12,    q13,    [sp, #-0x20]!
    stp     q14,    q15,    [sp, #-0x20]!
    stp     q16,    q17,    [sp, #-0x20]!
    stp     q18,    q19,    [sp, #-0x20]!
    stp     q20,    q21,    [sp, #-0x20]!
    stp     q22,    q23,    [sp, #-0x20]!
    stp     q24,    q25,    [sp, #-0x20]!
    stp     q26,    q27,    [sp, #-0x20]!
    stp     q28,    q29,    [sp, #-0x20]!
    stp     q30,    q31,    [sp, #-0x20]!
// Push exception LR for PC and spsr
    get_elr_elx x0
    get_spsr_elx x1
    stp     x0,     x1,     [sp, #-0x10]!
// Push fpcr and fpsr
    mrs     x0, fpsr
    mrs     x1, fpcr
    stp     x0,     x1,     [sp, #-0x10]!
.endm

// Must match inverse order of push_interrupt_context
.macro pop_interrupt_context
// Pop fpcr and fpsr
    ldp     x0,     x1,     [sp], #0x10
// Restore fpcr and fpsr
    msr     fpcr, x1
    msr     fpsr, x0
// Pop pc and spsr
    ldp     x0,     x1,     [sp], #0x10
// Restore exception LR for PC and spsr
    set_spsr_elx x1
    set_elr_elx x0
// Pop q0-q31
    ldp     q30,    q31,    [sp], #0x20
    ldp     q28,    q29,    [sp], #0x20
    ldp     q26,    q27,    [sp], #0x20
    ldp     q24,    q25,    [sp], #0x20
    ldp     q22,    q23,    [sp], #0x20
    ldp     q20,    q21,    [sp], #0x20
    ldp     q18,    q19,    [sp], #0x20
    ldp     q16,    q17,    [sp], #0x20
    ldp     q14,    q15,    [sp], #0x20
    ldp     q12,    q13,    [sp], #0x20
    ldp     q10,    q11,    [sp], #0x20
    ldp     q8,     q9,     [sp], #0x20
    ldp     q6,     q7,     [sp], #0x20
    ldp     q4,     q5,     [sp], #0x20
    ldp     q2,     q3,     [sp], #0x20
    ldp     q0,     q1,     [sp], #0x20
// Pop x0-x21, lr
    ldp     x20,    x21,    [sp], #0x10
    ldp     x18,    x19,    [sp], #0x10
    ldp     x16,    x17,    [sp], #0x10
    ldp     x14,    x15,    [sp], #0x10
    ldp     x12,    x13,    [sp], #0x10
    ldp     x10,    x11,    [sp], #0x10
    ldp     x8,     x9,     [sp], #0x10
    ldp     x6,     x7,     [sp], #0x10
    ldp     x4,     x5,     [sp], #0x10
    ldp     x2,     x3,     [sp], #0x10
    ldp     x0,     x1,     [sp], #0x10
    ldp     x0,     lr,     [sp], #0x10

// Must clear reservations here to ensure consistency with atomic operations
    clrex
.endm

// IRQ: GICv3 Group 1 (non-secure) interrupts, acknowledged through the CPU interface system registers.
// (FIQs are Group 0 / Secure Group 1, which BL31 routes to EL3: we should never get one.)
handle_irq:
    push_interrupt_context

    // Acknowledge: read ICC_IAR1_EL1. (GICv3 has no source-CPU field: the INTID is the whole value.)
    mrs     x0, S3_0_C12_C12_0      // ICC_IAR1_EL1
    and     w1, w0, #0xFFFFFF       // INTID

    // Skip if spurious (1020-1023)
    cmp     w1, #1020
    b.hs    exit_irq_handler

    str     x0, [sp, #-16]!         // save IAR value for EOIR (keep SP 16-byte aligned for the call)

    // enable interupts:
    msr     daifclr, #(1<<1)

    mov     w0, w1                  // pass interrupt ID to ISRHandler
    bl      ISRHandler

    // disable interupts:
    msr     daifset, #(1<<1)

    ldr     x0, [sp], #16

    // End of interrupt: write ICC_EOIR1_EL1 (EOImode = 0: this also deactivates it)
    msr     S3_0_C12_C12_1, x0      // ICC_EOIR1_EL1
    isb

exit_irq_handler:

    pop_interrupt_context

    eret

unhandled_int:
    b       .

// Print a label (up to 8 chars, packed little-endian into a register) followed by a hex value
.macro print_label_hex label_reg, value_reg
    mov     x26, \label_reg
1:  and     x0, x26, #0xFF
    cbz     x0, 2f
    bl      putchar_s
    lsr     x26, x26, #8
    b       1b
2:  mov     x0, \value_reg
    bl      early_puthex64
.endm

// Dump: exception type tag (x21), ESR, ELR (faulting PC), FAR (faulting address),
// LR (x30, e.g. the return address after a bad blr), and SP. Then hang.
// x19-x28 are callee-saved, so they survive the putchar_s/early_puthex64 calls.
.section .text
.type exception_dump, @function
exception_dump:
    mov     x23, x30
    mov     x24, sp
    get_esr_elx x22
    get_elr_elx x25
    get_far_elx x27
    mov     x0, '\n'
    bl      putchar_s
    mov     x0, 'X'
    bl      putchar_s
    mov     x0, x21
    bl      early_puthex64
    mov     x0, '\n'
    bl      putchar_s
    mov     x0, x22
    bl      early_puthex64
    mov     x0, '\n'
    bl      putchar_s
    ldr     x28, =0x3d524c45        // "ELR="
    print_label_hex x28, x25
    ldr     x28, =0x3d5241462020    // "  FAR="
    print_label_hex x28, x27
    ldr     x28, =0x3d524c2020      // "  LR="
    print_label_hex x28, x23
    ldr     x28, =0x3d50532020      // "  SP="
    print_label_hex x28, x24
    mov     x0, '\n'
    bl      putchar_s
    mov     x0, x22
    bl      print_esr_description
    b       .
.ltorg

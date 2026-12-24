/*
 * Cortex-M fault entry + synthetic unwind frame.
 *
 * On exception entry the hardware pushes R0-R3, R12, LR, PC, xPSR (and the
 * FP extension S0-S15/FPSCR when EXC_RETURN bit 4 is clear).  R4-R11 are not
 * stacked, so the handler saves them itself.
 *
 * libgcc's ARM EHABI unwinder walks from one function's stack frame to its
 * caller by executing the unwind opcodes stored in .ARM.exidx.  A fault
 * handler has no ordinary call chain to the interrupted function, so this
 * file manufactures the missing link: the `bl fault_handler_c` below is
 * covered by a hand-written .fnstart/.unwind_raw entry that makes the
 * unwinder pop the hardware exception frame as if it were a normal caller
 * frame.
 *
 * Register contract with the raw unwind opcodes:
 *   r11 = F, base of the hardware core frame (R0..xPSR)
 *   r10 = saved R4-R8/R10/R11 block on the handler stack
 *   r9  = SP at the moment of the fault (F + frame size + alignment pad)
 *
 * ARMv8-M differences are normalized here before entering the C handler:
 *   - EXC_RETURN bit 6 (S): a Secure handler handling a Non-secure fault must
 *     read the banked MSP_NS/PSP_NS instead of MSP/PSP.  Only tried in a
 *     Secure build (-mcmse), where reading the NS registers is allowed.
 *   - EXC_RETURN bit 5 (DCRS): when clear, the hardware stacked an additional
 *     state context below the core frame:
 *       [+0x00 integrity signature][+0x04 reserved][+0x08..+0x24 R4..R11]
 *     The core frame base is then SP+0x28, and R4-R11 are copied from the
 *     context into the canonical handler block instead of live registers.
 *
 * The r9 value cannot be restored from the exception frame (it is not part
 * of the hardware-stacked set), and the unwind opcodes consume it last.  It
 * is only used as the SP for the interrupted frame; GCC never uses r9 as a
 * frame pointer, so losing its interrupted value does not affect the walk.
 *
 * See README.md in this directory for the full design and limitations.
 */

#if !defined(__ARM_ARCH_7M__) && !defined(__ARM_ARCH_7EM__) && \
    !defined(__ARM_ARCH_8M_MAIN__) && !defined(__ARM_ARCH_8_1M_MAIN__)
#error "xeno_backtrace requires ARMv7-M or ARMv8-M mainline"
#endif

    .syntax unified
    .thumb

    .section .after_vectors,"ax",%progbits

/* ------------------------------------------------------------------ */
/* Vector entries.  Each records the fault id in r2 and falls through   */
/* to the common entry.                                                 */
/* ------------------------------------------------------------------ */

    .global HardFault_Handler
    .type   HardFault_Handler, %function
    .thumb_func
HardFault_Handler:
    movs    r2, #0
    b       .Lfault_common
    .size   HardFault_Handler, . - HardFault_Handler

    .global MemManage_Handler
    .type   MemManage_Handler, %function
    .thumb_func
MemManage_Handler:
    movs    r2, #1
    b       .Lfault_common
    .size   MemManage_Handler, . - MemManage_Handler

    .global BusFault_Handler
    .type   BusFault_Handler, %function
    .thumb_func
BusFault_Handler:
    movs    r2, #2
    b       .Lfault_common
    .size   BusFault_Handler, . - BusFault_Handler

    .global UsageFault_Handler
    .type   UsageFault_Handler, %function
    .thumb_func
UsageFault_Handler:
    movs    r2, #3
    b       .Lfault_common
    .size   UsageFault_Handler, . - UsageFault_Handler

#if defined(__ARM_FEATURE_CMSE)
    .global SecureFault_Handler
    .type   SecureFault_Handler, %function
    .thumb_func
SecureFault_Handler:
    movs    r2, #4
    b       .Lfault_common
    .size   SecureFault_Handler, . - SecureFault_Handler
#endif

/* ------------------------------------------------------------------ */
/* Common entry.                                                       */
/*                                                                     */
/* In:  LR = EXC_RETURN                                                */
/*      r2 = fault id                                                  */
/* Out: calls fault_handler_c(F, EXC_RETURN, fault id, saved regs)      */
/* ------------------------------------------------------------------ */

    .thumb_func
.Lfault_common:
    /*
     * Pick the stack the exception frame was pushed on.
     *
     * EXC_RETURN bit 6 (S) selects the Secure (1) or Non-secure (0) stack
     * bank.  For a same-state exception, EXC_RETURN bit 2 (SPSEL) is the
     * pre-exception MSP/PSP selection.  For a cross-state exception on
     * ARMv8-M (Secure handler, Non-secure fault), bit 2 instead holds the
     * Secure bank's saved CONTROL.SPSEL, so the frame's SP selection must
     * come from CONTROL_NS.SPSEL, which exception entry leaves untouched.
     * Only a Secure build (-mcmse, __ARM_FEATURE_CMSE == 3) may read the NS
     * bank registers/control, and only when bit 6 says the frame is there.
     * The CPU already updated the selected stack pointer to the lowest
     * address of the stacked frame, so r12 is the full frame base.
     */
#if defined(__ARM_FEATURE_CMSE) && (__ARM_FEATURE_CMSE == 3)
    tst     lr, #0x40           /* bit 6: 1 = Secure stack, 0 = NS stack */
    bne     .Lstack_secure
    mrs     r3, control_ns
    tst     r3, #2              /* CONTROL_NS.SPSEL: 0 = MSP_NS, 1 = PSP_NS */
    ite     eq
    mrseq   r12, msp_ns
    mrsne   r12, psp_ns
    b       .Lstack_done
.Lstack_secure:
    tst     lr, #4
    ite     eq
    mrseq   r12, msp
    mrsne   r12, psp
.Lstack_done:
#else
    tst     lr, #4
    ite     eq
    mrseq   r12, msp
    mrsne   r12, psp
#endif

    /*
     * Build the canonical callee-saved block on the handler stack, above
     * the C handler's own frame.  Layout must match callee_saved_t:
     * r4,r5,r6,r7,r8,r10,r11,r9.
     */
    sub     sp, sp, #32
    tst     lr, #0x20           /* DCRS bit 5: 0 = additional state context */
    beq     .Lcallee_stacked

    /* Default stacking: R4-R11 are live registers. */
    stmia   sp, {r4-r8, r10, r11}
    str     r9, [sp, #28]
    mov     r11, r12            /* r11 = core frame base */
    b       .Lcallee_done

    /*
     * Additional state context is present at r12:
     *   [+0x00 sig][+0x04 rsvd][+0x08..+0x24 r4..r11]
     * The core frame starts at r12 + 0x28.  Copy R4-R11 into the canonical
     * block, moving R9 to the trailing slot and R10/R11 up by one.
     */
.Lcallee_stacked:
    ldr     r3, [r12, #0x08]
    str     r3, [sp, #0]
    ldr     r3, [r12, #0x0C]
    str     r3, [sp, #4]
    ldr     r3, [r12, #0x10]
    str     r3, [sp, #8]
    ldr     r3, [r12, #0x14]
    str     r3, [sp, #12]
    ldr     r3, [r12, #0x18]
    str     r3, [sp, #16]
    ldr     r3, [r12, #0x20]
    str     r3, [sp, #20]
    ldr     r3, [r12, #0x24]
    str     r3, [sp, #24]
    ldr     r3, [r12, #0x1C]
    str     r3, [sp, #28]
    add     r11, r12, #0x28     /* r11 = core frame base */

.Lcallee_done:
    mov     r10, sp             /* saved-register block */

    /*
     * Compute the interrupted SP: core frame base + frame size, plus the
     * 4-byte pad the hardware inserted when the pre-exception SP was not
     * 8-byte aligned (recorded in stacked xPSR bit 9).  The additional
     * state context sits below the core frame, so r11 already accounts for
     * it.  The FP frame is 0x20 + 0x48 = 0x68 on ARMv7-M and ARMv8-M alike
     * (on MVE the VPR lives in the FP context, same size).
     */
    ldr     r3, [r11, #0x1C]    /* stacked xPSR */
    ubfx    r9, r3, #9, #1
    lsl     r9, r9, #2          /* 0 or 4 */

    tst     lr, #0x10
    ite     eq
    addeq   r9, r9, #0x68
    addne   r9, r9, #0x20
    add     r9, r9, r11         /* r9 = interrupted SP */

    mov     r0, r11             /* arg 0: exception_frame_t * */
    mov     r1, lr              /* arg 1: EXC_RETURN */
    mov     r3, r10             /* arg 3: saved R4-R11 */

    /*
     * The unwinder reaches this call site through fault_handler_c's saved
     * LR.  The hand-written unwind record below describes the exception
     * frame as the caller frame of this "function".
     */
    .fnstart
.Lfault_bl:
    bl      fault_handler_c
    .unwind_raw 0, 0x9b, 0xb1, 0x0f, 0x8d, 0x00, 0x9a, 0x80, 0xdf, 0x99, 0xb0
    .fnend

.Lfault_hang:
    b       .Lfault_hang

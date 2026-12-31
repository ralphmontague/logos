// Logos stdlib — fiber context switch for AArch64 (AAPCS64), ADR 0068.
//
// FiberCtx is seven words (stdlib/lcm/rt/fiber/fiber.logos); here only word 6
// (offset 48) is used: the saved stack pointer. The callee-saved registers
// (x19..x28, x29, x30, d8..d15) are saved on the fiber's own stack, in a
// 160-byte frame below that pointer.

    .text
    .p2align 2

// logos_fiber_switch(from: *mut FiberCtx, to: *const FiberCtx)
    .globl  logos_fiber_switch
    .type   logos_fiber_switch, %function
logos_fiber_switch:
    sub     sp, sp, #160
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    stp     d8,  d9,  [sp, #96]
    stp     d10, d11, [sp, #112]
    stp     d12, d13, [sp, #128]
    stp     d14, d15, [sp, #144]
    mov     x9, sp
    str     x9, [x0, #48]

    ldr     x9, [x1, #48]
    mov     sp, x9
    ldp     x19, x20, [sp, #0]
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    ldp     d8,  d9,  [sp, #96]
    ldp     d10, d11, [sp, #112]
    ldp     d12, d13, [sp, #128]
    ldp     d14, d15, [sp, #144]
    add     sp, sp, #160
    ret
    .size   logos_fiber_switch, .-logos_fiber_switch

// logos_fiber_ctx_init(ctx: *mut FiberCtx, top: i64, f: i64, arg: i64)
//   top is 16-byte aligned. Builds the frame logos_fiber_switch restores:
//   x19 = f, x20 = arg, x29 = 0, x30 = logos_fiber_entry, the rest zero.
    .globl  logos_fiber_ctx_init
    .type   logos_fiber_ctx_init, %function
logos_fiber_ctx_init:
    sub     x9, x1, #160
    stp     x2,  x3,  [x9, #0]
    stp     xzr, xzr, [x9, #16]
    stp     xzr, xzr, [x9, #32]
    stp     xzr, xzr, [x9, #48]
    stp     xzr, xzr, [x9, #64]
    adr     x10, logos_fiber_entry
    stp     xzr, x10, [x9, #80]
    stp     xzr, xzr, [x9, #96]
    stp     xzr, xzr, [x9, #112]
    stp     xzr, xzr, [x9, #128]
    stp     xzr, xzr, [x9, #144]
    stp     xzr, xzr, [x0, #0]
    stp     xzr, xzr, [x0, #16]
    stp     xzr, xzr, [x0, #32]
    str     x9,       [x0, #48]
    ret
    .size   logos_fiber_ctx_init, .-logos_fiber_ctx_init

// logos_fiber_entry: the first return of a new fiber lands here, sp = top.
    .globl  logos_fiber_entry
    .type   logos_fiber_entry, %function
logos_fiber_entry:
    mov     x0, x20
    blr     x19
    bl      logos_fiber_done
    brk     #1
    .size   logos_fiber_entry, .-logos_fiber_entry

// logos_get_fiber_entry_addr() -> i64
    .globl  logos_get_fiber_entry_addr
    .type   logos_get_fiber_entry_addr, %function
logos_get_fiber_entry_addr:
    adr     x0, logos_fiber_entry
    ret
    .size   logos_get_fiber_entry_addr, .-logos_get_fiber_entry_addr

    .section .note.GNU-stack,"",%progbits

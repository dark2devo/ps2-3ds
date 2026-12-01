@ coro_arm.s -- the coroutine context switch of the 3DS platform layer
@ (ps2rt/rt_platform.h), ARM mode, AAPCS (devkitARM, -mfloat-abi=hard).
@
@ A context (struct rt_coro, coro_3ds.c) starts with the callee-saved state:
@   word 0..7   r4-r11
@   word 8      sp
@   word 9      lr (where the switch returns to)
@   word 10..25 d8-d15 (offset 40, 8-byte aligned)
@ Everything else is caller-saved under the AAPCS, so a switch is a call
@ that returns on another stack. FPSCR is not switched: every coroutine
@ runs with the rounding mode set once at boot.

    .arm
    .fpu    vfp
    .text
    .align 2

@ void rt_coro_switch(rt_coro *from, rt_coro *to)
    .global rt_coro_switch
    .type   rt_coro_switch, %function
rt_coro_switch:
    mov     r2, sp
    stmia   r0!, {r4-r11}
    stmia   r0!, {r2, lr}
    vstmia  r0, {d8-d15}
    ldmia   r1!, {r4-r11}
    ldmia   r1!, {r2, lr}
    vldmia  r1, {d8-d15}
    mov     sp, r2
    bx      lr
    .size   rt_coro_switch, . - rt_coro_switch

@ The first switch into a fresh coroutine returns here (its saved lr):
@ r4 holds the rt_coro, sp the top of its stack. rt_coro_entry never
@ returns.
    .global rt_coro_start
    .type   rt_coro_start, %function
rt_coro_start:
    mov     r0, r4
    mov     lr, #0
    b       rt_coro_entry
    .size   rt_coro_start, . - rt_coro_start

/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Valve's radio report filter (Puck 6AC6869B), at 0xa472 "cmp r0, #0x41 ; ldrb.w r2, [r5, r8]"
 * (r0 = report ID, r4 = the slot, r6 = the TLV, r2 = its length) now branches here. */
    .syntax unified
    .thumb
    .text
    .global xi_tlv_tramp
    .thumb_func
xi_tlv_tramp:
#ifdef XI_DIAG
    push    {r0, r1, r2, r3, ip, lr}
    mov     r1, r4              @ slot
    bl      xi_count            @ (report ID, slot): per-second counters
    pop     {r0, r1, r2, r3, ip, lr}
#endif
    ldrb.w  r2, [r5, r8]        @ moved from 0xa474
    cmp     r0, #0x70
    beq     1f
    cmp     r0, #0x41           @ moved from 0xa472: the flags for "bne" at 0xa478
    ldr     ip, =0xa479
    bx      ip
1:  mov     r0, r4              @ slot
    adds    r1, r6, #2          @ report (ID first)
    bl      xi_tlv              @ (slot, report, length)
    ldr     ip, =0xa367         @ next TLV
    bx      ip
    .ltorg

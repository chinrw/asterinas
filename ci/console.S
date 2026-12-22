/* SPDX-License-Identifier: MPL-2.0 */
.section .text
.globl _start
_start:
    li a6, 0
    li a7, 0x10
    ecall
    bnez a0, done
    beqz a1, done
    li a6, 3
    li a7, 0x10
    li a0, 0x53525354
    ecall
    bnez a0, done
    beqz a1, done
    li t0, 0x10000000
    la t1, greeting
write:
    lbu t2, 0(t1)
    beqz t2, shutdown
    sb t2, 0(t0)
    addi t1, t1, 1
    j write
shutdown:
    li a0, 0
    li a1, 0
    li a6, 0
    li a7, 0x53525354
    ecall
done:
    wfi
    j done
greeting:
    .asciz "NIX_SBI_HANDOFF_OK\n"

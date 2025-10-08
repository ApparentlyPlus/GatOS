/*
 * ISR.S - x86_64 Interrupt setup
 *
 * Based on: https://github.com/dreamportdev/Osdev-Notes/blob/master/02_Architecture/05_InterruptHandling.md
 *
 * We save/restore the GPRs ourselves (no pusha/popa in long mode) on the stack. On entry
 * the cpu has already pushed an iret frame: ss, rsp, rflags, cs, rip, plus an error code
 * for some vectors.
 */

.intel_syntax noprefix

.extern interrupt_dispatcher

.section .text
.code64

# -----------------------------------------------------------------------------
# generic_interrupt_handler:
# This is where all interrupts and exceptions eventually land.
# It saves all general purpose registers, calls the C interrupt dispatcher,
# and then restores all registers and returns from the interrupt.
# -----------------------------------------------------------------------------
.align 16
generic_interrupt_handler:

    // First, save all general purpose registers to the stack
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    // Call our C interrupt dispatcher
    // with the current stack pointer as argument
    mov rdi, rsp
    call interrupt_dispatcher

    // After the dispatcher returns, we need to restore the stack pointer
    // from the output of the dispatcher (in rax)
    mov rsp, rax

    // Restore all general purpose registers
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    // A thing to notice is that we added 16 bytes to the stack before the iret. 
    // This is because there will be an error code (real or dummy) and the vector number that we need to remove, 
    // so that the iret frame is at the top of the stack. If we don't do this, iret will use the wrong data and likely 
    // trigger a general protection fault.

    add rsp, 16

    // Return from the interrupt
    iretq


/*
 * One stub per vector, each pushes the vector number (plus a dummy error code when the cpu
 * doesn't push one) before calling the generic stub.
 */

.macro GENERATE_INTERRUPT_HANDLER num
    .align 16
    .global interrupt_handler_\num
    interrupt_handler_\num:

    // If the vector has error code (from the known ones), 
    // push just the vector number alone, otherwise push a dummy error code (0) first.

    .if \num == 8 || \num == 10 || \num == 11 || \num == 12 || \num == 13 || \num == 14 || \num == 17
        push \num
    .else
        push 0
        push \num
    .endif

    jmp generic_interrupt_handler
.endm

.altmacro

// Generate all 256 handlers
.set i, 0
.rept 256
    GENERATE_INTERRUPT_HANDLER %i
    .set i, i+1
.endr
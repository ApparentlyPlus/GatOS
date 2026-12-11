/*
 * syscall.c - Syscall initialization and dispatching
 *
 * Author: u/ApparentlyPlus
 */

#include <kernel/caps.h>
#include <kernel/sys/syscall.h>
#include <arch/x86_64/cpu/cpu.h>
#include <arch/x86_64/cpu/gdt.h>
#include <arch/x86_64/cpu/msr.h>
#include <kernel/sys/scheduler.h>
#include <kernel/sys/process.h>
#include <klibc/stdio.h>
#include <kernel/memory/vmm.h>
#include <kernel/drivers/tty.h>
#include <kernel/drivers/serial.h>
#include <kernel/debug.h>
#include <kernel/memory/heap.h>
#include <kernel/sys/timers.h>
#include <kernel/sys/power.h>
#include <klibc/string.h>

#ifdef GATA_CAP_THREADS

extern void syscall_entry(void);

// Frame pointer of the last dispatcher call mod 16, a correctly aligned call leaves 0. Only test builds write it
volatile uint8_t syscall_frame_mod16 = 0xFF;

void syscall_init(void) {
    uint64_t efer = read_msr(MSR_EFER);
    efer |= EFER_SCE; 
    write_msr(MSR_EFER, efer);

    // STAR MSR layout:
    //   STAR[47:32] = kernel CS base (SYSCALL loads CS=base, SS=base+8)
    //   STAR[63:48] = user CS/SS base (SYSRET loads CS=base+16, SS=base+8)
    //
    // GDT order: 0x08=KCode, 0x10=KData, 0x18=UData(DPL3), 0x20=UCode(DPL3)
    //
    // We set the user base to 0x13 (= 0x10 | RPL3) so that SYSRETQ computes:
    //   CS = 0x13 + 16 = 0x23 = USER_CS
    //   SS = 0x13 + 8  = 0x1B = USER_DS
    //
    // This avoids reliance on the CPU forcing SS.RPL=3, which certain Intel
    // microarchitectures fail to do (producing SS=0x18 instead of 0x1B)
    // Author's Note: Oooooof dude, this was a pain to figure out, thanks google

    uint64_t star = ((uint64_t)0x13 << 48) | ((uint64_t)0x08 << 32);
    write_msr(MSR_STAR, star);

    write_msr(MSR_LSTAR, (uint64_t)syscall_entry);

    /* Author's Note:
     *
     * IF (bit 9) and DF (bit 10), plus everything ring 3 can set with popf that would hurt us here:
     *
     * TF (bit 8) would single-step the first kernel instruction while rsp is still the user's
     * AC (bit 18) would switch SMAP off for the whole syscall
     * NT (bit 14) would make an iretq fault
     */ 
    write_msr(MSR_FMASK, 0x100 | 0x200 | 0x400 | 0x4000 | 0x40000);

    LOGF("[SYSCALL] Syscall interface initialized.\n");
}

/*
 * copy_user - Copies n bytes between a user buffer and the kernel, 1KiB at a time with interrupts
 * off, checking each chunk right before touching it (another thread may unmap it in between)
 */
static bool copy_user(vmm_t* vmm, void* dst, const void* src, size_t n, bool to_user) {
    uintptr_t user = (uintptr_t)(to_user ? dst : src);
    size_t need = VM_FLAG_USER | (to_user ? VM_FLAG_WRITE : 0);

    for (size_t done = 0; done < n; ) {
        size_t c = n - done < 1024 ? n - done : 1024;
        bool ints = intr_save();
        if (!vmm_check_buffer(vmm, (void*)(user + done), c, need)) {
            intr_restore(ints);
            return false;
        }
        // SMAP must be relaxed while touching user memory
        smap_allow();
        kmemcpy((uint8_t*)dst + done, (const uint8_t*)src + done, c);
        smap_deny();
        intr_restore(ints);
        done += c;
    }
    return true;
}

/*
 * syscall_dispatcher - Called from syscall_entry.S with the cpu_context_t from the thread's kernel stack
 */
void syscall_dispatcher(cpu_context_t* regs) {
#ifdef TEST_BUILD
    syscall_frame_mod16 = (uintptr_t)__builtin_frame_address(0) & 15;
#endif
    thread_t* current = sched_current();
    if (!current) return;

    uint64_t syscall_num = regs->rax;

    switch (syscall_num) {
        case SYS_EXIT:
            sched_exit();
            break;

        case SYS_WRITE: {
            const char* buf = (const char*)regs->rdi;
            size_t len = (size_t)regs->rsi;
            tty_t* tty = current->process ? current->process->tty : NULL;
            if (!buf || len == 0 || !current->process) {
                regs->rax = (uint64_t)-1;
                break;
            }
            if (len > 65536) len = 65536;

            // Own the TTY for the whole write, so its 4KB chunks stay together
            char kbuf[4096];
            bool held = tty_lock_output(tty);
            for (size_t done = 0; done < len; ) {
                size_t block = len - done < sizeof(kbuf) ? len - done : sizeof(kbuf);
                if (!copy_user(current->process->vmm, kbuf, buf + done, block, false)) {
                    tty_unlock_output(tty, held);
                    LOGF("[SYSCALL] SYS_WRITE: Invalid buffer pointer 0x%lx (len: %zu) from thread '%s' (PID %u)\n", (uintptr_t)buf, len, current->name, current->process->pid);
                    sched_exit();
                }
                // Serial builds too: their TTY has no console, so tty_write sends it to COM1
                if (tty) tty_write(tty, kbuf, block);
                done += block;
            }
            tty_unlock_output(tty, held);
            regs->rax = (uint64_t)len;
            break;
        }

        case SYS_MMAP: {
            void* addr = (void*)regs->rdi;
            size_t length = (size_t)regs->rsi;
            size_t vm_flags = (size_t)regs->rdx;

            // Don't allow userspace to set flags other than these
            size_t user_allowed_flags = VM_FLAG_WRITE | VM_FLAG_EXEC | VM_FLAG_LAZY;
            vm_flags &= user_allowed_flags;

            // Enforce W^X: no mapping may be both writable and executable
            if ((vm_flags & VM_FLAG_WRITE) && (vm_flags & VM_FLAG_EXEC)) {
                regs->rax = (uint64_t)-1;
                break;
            }

            void* out_addr = NULL;
            vmm_status_t status;

            if (addr) {
                status = vmm_alloc_at(current->process->vmm, addr, length, vm_flags | VM_FLAG_USER, NULL, &out_addr);
            } else {
                status = vmm_alloc(current->process->vmm, length, vm_flags | VM_FLAG_USER, NULL, &out_addr);
            }

            if (status == VMM_OK) {
                regs->rax = (uint64_t)out_addr;
            } else {
                regs->rax = (uint64_t)-1;
            }
            break;
        }

        case SYS_MUNMAP: {
            void* addr = (void*)regs->rdi;
            regs->rax = vmm_free(current->process->vmm, addr) == VMM_OK ? 0 : (uint64_t)-1;
            break;
        }

        case SYS_YIELD:
            sched_yield();
            regs->rax = 0;
            break;

        case SYS_SLEEP_MS: {
            uint64_t ms = regs->rdi;
            sched_sleep(ms);
            regs->rax = 0;
            break;
        }

        case SYS_READ: {
            char* buf = (char*)regs->rdi;
            size_t count = (size_t)regs->rsi;
            tty_t* tty = current->process ? current->process->tty : NULL;
            if (!buf || count == 0 || !tty) {
                regs->rax = (uint64_t)-1;
                break;
            }

            // Don't allow reading more than 4096 bytes at once to prevent abuse
            // The TTY buffer is only 4096 bytes anyway, so this is more than enough
            if (count > 4096) count = 4096;
            if (!vmm_check_buffer(current->process->vmm, buf, count, VM_FLAG_USER | VM_FLAG_WRITE)) {
                LOGF("[SYSCALL] SYS_READ: invalid buffer 0x%lx (len: %zu) from '%s'\n", (uintptr_t)buf, count, current->name);
                regs->rax = (uint64_t)-1;
                break;
            }

            // Read into a stack buffer instead of a per call kmalloc, then copy out
            char kbuf[4096];
            size_t n = tty_read(tty, kbuf, count);
            if (!copy_user(current->process->vmm, buf, kbuf, n, true)) sched_exit();
            regs->rax = (uint64_t)n;
            break;
        }

        case SYS_TTY_CTRL: {
            uint64_t cmd = regs->rdi;
            uint64_t arg2 = regs->rsi;

            #ifdef GATA_OUTPUT_SERIAL

            // Screen control is ANSI on COM1, written through the TTY like the text it styles
            tty_t* tty = current->process->tty;
            switch (cmd) {
                case TTY_CTRL_CLEAR:
                    tty_write(tty, "\x1b[2J\x1b[H", 7);
                    regs->rax = 0;
                    break;
                case TTY_CTRL_CURSOR:
                    tty_write(tty, (arg2 & 0xFF) ? "\x1b[?25h" : "\x1b[?25l", 6);
                    regs->rax = 0;
                    break;
                case TTY_CTRL_GET_DIMS:
                    regs->rax = ((uint64_t)24 << 32) | (uint64_t)80;
                    break;
                case TTY_CTRL_SET_COLOR: {

                    static const int a[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
                    char seq[24];
                    int fg = (int)(arg2 & 0xF), bg = (int)((arg2 >> 8) & 0xF);
                    int n = ksnprintf(seq, sizeof(seq), "\x1b[%d;%dm",
                              (fg & 8) ? 90 + a[fg & 7] : 30 + a[fg & 7],
                              (bg & 8) ? 100 + a[bg & 7] : 40 + a[bg & 7]);
                    tty_write(tty, seq, (size_t)n);
                    regs->rax = 0;
                    break;
                }
                // The TTY still exists for its line discipline, it just has no console
                case TTY_CTRL_SET_MODE:
                    tty_set_mode(tty, (arg2 & TTY_MODE_RAW) != 0, (arg2 & TTY_MODE_ECHO) != 0);
                    regs->rax = 0;
                    break;
                case TTY_CTRL_PENDING:
                    regs->rax = (uint64_t)tty_pending(tty);
                    break;
                default:
                    regs->rax = (uint64_t)-1;
                    break;
            }
            #else
            tty_t* tty = current->process->tty;
            if (!tty || !tty->console) {
                regs->rax = (uint64_t)-1;
                break;
            }

            switch (cmd) {
                case TTY_CTRL_CLEAR:
                    con_clear(tty->console, CONSOLE_COLOR_BLACK);
                    regs->rax = 0;
                    break;
                case TTY_CTRL_CURSOR: {
                    uint8_t enabled = arg2 & 0xFF;
                    con_enable_cursor(tty->console, enabled);
                    regs->rax = 0;
                    break;
                }
                case TTY_CTRL_GET_DIMS: {
                    // height in high 32 bits, width in low 32
                    uint32_t width = (uint32_t)tty->console->width;
                    uint32_t height = (uint32_t)(tty->console->height - tty->console->header_rows);
                    regs->rax = ((uint64_t)height << 32) | (uint64_t)width;
                    break;
                }
                case TTY_CTRL_SET_COLOR: {
                    // bg in the next byte, fg in the low byte
                    uint8_t fg = (uint8_t)(arg2 & 0xFF);
                    uint8_t bg = (uint8_t)((arg2 >> 8) & 0xFF);
                    con_set_color(tty->console, fg, bg);
                    regs->rax = 0;
                    break;
                }
                case TTY_CTRL_SET_MODE:
                    tty_set_mode(tty, (arg2 & TTY_MODE_RAW) != 0, (arg2 & TTY_MODE_ECHO) != 0);
                    regs->rax = 0;
                    break;
                case TTY_CTRL_PENDING:
                    regs->rax = (uint64_t)tty_pending(tty);
                    break;
                default:
                    regs->rax = (uint64_t)-1;
                    break;
            }
            #endif
            break;
        }

        case SYS_POWEROFF:
            power_off();
            break;

        case SYS_REBOOT:
            reboot();
            break;

        case SYS_SET_FS_BASE: {
            uint64_t base = regs->rdi;
            // don't let userspace point FS into kernel memory
            if (base >= 0x0000800000000000ULL) {
                regs->rax = (uint64_t)-1;
                break;
            }
            current->fs_base = base;
            write_msr(MSR_FS_BASE, base);
            regs->rax = 0;
            break;
        }

        case SYS_DEBUG_WRITE: {
            const char* buf = (const char*)regs->rdi;
            size_t len = (size_t)regs->rsi;

            if (!buf || len == 0) {
                regs->rax = (uint64_t)-1;
                break;
            }
            if (len > 4096) len = 4096;

            char kbuf[1024];
            for (size_t done = 0; done < len; ) {
                size_t n = len - done < sizeof(kbuf) ? len - done : sizeof(kbuf);
                if (!copy_user(current->process->vmm, kbuf, buf + done, n, false)) {
                    LOGF("[SYSCALL] SYS_DEBUG_WRITE: invalid buffer 0x%lx (len: %zu) from '%s'\n", (uintptr_t)buf, len, current->name);
                    regs->rax = (uint64_t)-1;
                    goto debug_write_done;
                }
                serial_write_len_port(SERIAL_COM3, kbuf, n);
                done += n;
            }
            regs->rax = (uint64_t)len;
            debug_write_done:
            break;
        }

        case SYS_TIME_NS:
            regs->rax = get_uptime_ns();
            break;

        default:
            LOGF("[SYSCALL] Unknown syscall: %lu from thread '%s' (PID %u)\n", syscall_num, current->name, current->process ? current->process->pid : 0);

            sched_exit();
            break;
    }
}

#endif // GATA_CAP_THREADS

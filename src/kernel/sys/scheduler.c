/*
 * scheduler.c - Round-Robin Scheduler implementation
 *
 * Author: u/ApparentlyPlus
 */

#include <kernel/caps.h>
#include <kernel/sys/scheduler.h>
#include <kernel/drivers/tty.h>
#include <kernel/sys/timers.h>
#include <kernel/sys/process.h>
#include <kernel/sys/panic.h>
#include <arch/x86_64/cpu/gdt.h>
#include <arch/x86_64/cpu/cpu.h>
#include <arch/x86_64/cpu/msr.h>
#include <arch/x86_64/cpu/interrupts.h>
#include <kernel/memory/heap.h>
#include <kernel/debug.h>
#include <klibc/avl.h>
#include <klibc/string.h>
#include <klibc/stdio.h>

#ifdef GATA_CAP_THREADS

// Scheduler state
static thread_t* cur = NULL;
static thread_t* rq_head = NULL;
static thread_t* rq_tail = NULL;

// CPU utilisation, in nanoseconds of uptime (updated in IRQ context, no locking needed)
static volatile uint64_t ticks_total = 0;
static volatile uint64_t ticks_idle = 0;
static uint64_t last_switch_ns = 0;

static avl_tree_t sleep_tree;
static thread_t* dead_head = NULL;

static thread_t* idle = NULL;
static process_t* idle_proc = NULL;

static bool sched_on = false;

// Lazy FPU, track which thread's state is live in the FPU hardware
static thread_t* fpu_owner = NULL;

// Top of the dedicated per-CPU scheduler stack
uint64_t sched_stack_top = 0;
static void* sched_stack = NULL;

/*
 * sleep_cmp - Comparison function for the sleep tree
 */
static int sleep_cmp(const avl_node_t* a, const avl_node_t* b) {
    const thread_t* ta = AVL_ENTRY(a, thread_t, sleep_node);
    const thread_t* tb = AVL_ENTRY(b, thread_t, sleep_node);
    if (ta->wake_at < tb->wake_at) return -1;
    if (ta->wake_at > tb->wake_at) return 1;
    if (ta->tid < tb->tid) return -1;
    if (ta->tid > tb->tid) return 1;
    return 0;
}

/*
 * fpu_nm_handler - Handles the FPU not available interrupt
 */
static cpu_context_t* fpu_nm_handler(cpu_context_t* ctx) {

    // In here, we lazily save/restore the FPU state only when a thread that doesn't own the FPU tries to use it
    // This avoids unnecessary FPU state saves/restores on every context switch, which can be expensive

    __asm__ volatile("clts" ::: "memory");

    if (!cur) {
        if (fpu_owner) {
            fpu_save(fpu_owner->fpu);
            fpu_owner = NULL;
        }
        return ctx;
    }

    if (fpu_owner != cur) {
        if (fpu_owner)
            fpu_save(fpu_owner->fpu);
        fpu_restore(cur->fpu);
        fpu_owner = cur;
    }
    return ctx;
}

static void sched_add_dead(thread_t* thread);
static void sched_add_sleep(thread_t* thread);

/*
 * idle_thread_entry - Idles the core, watching rq_head so any sched_add() wakes it
 */
static void idle_thread_entry(void* arg) {
    (void)arg;
    while (1) {
        cpu_idle_on((void* volatile*)&rq_head);
        if (rq_head) sched_yield();
    }
}

/*
 * sched_fault - Kills the thread behind a ring 3 exception and schedules something else
 */
static cpu_context_t* sched_fault(cpu_context_t* ctx) {
    if (!sched_on || !cur || !cur->process) return NULL;

    char buf[256];
    int len;
    uint64_t vec = ctx->vector_number;

    if (vec == INT_PAGE_FAULT) {
        uint64_t cr2;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
        // null rip + instr fetch = thread fell off its entry point
        if (cr2 == 0 && (ctx->error_code & 16)) {
            len = ksnprintf(buf, sizeof(buf), "\n[Thread %u from %s (PID %u)] Returned from entry point (RIP: 0x%lx)\n",
                        cur->tid, cur->process->name, cur->process->pid, ctx->iret_rip);
        } else {
            len = ksnprintf(buf, sizeof(buf), "\n[Thread %u from %s (PID %u)] Segmentation Fault at 0x%lx (RIP: 0x%lx)\n",
                        cur->tid, cur->process->name, cur->process->pid, cr2, ctx->iret_rip);
        }
    } else {
        len = ksnprintf(buf, sizeof(buf), "\n[Thread %u from %s (PID %u)] %s (Vector %lu) at RIP: 0x%lx\n",
                        cur->tid, cur->process->name, cur->process->pid, exc_name(vec), vec, ctx->iret_rip);
    }

    if (cur->process->tty) tty_write(cur->process->tty, buf, (size_t)len);
    LOGF("[USERSPACE FAULT] %s", buf + 1);

    cur->state = T_DEAD;
    return sched_schedule(ctx);
}

/*
 * sched_init - Initializes the scheduler and creates the idle thread
 */
void sched_init(void) {
    idle_proc = process_create("idle_proc", active_tty);
    if (!idle_proc) panic("Failed to create idle process!");

    idle = thread_create(idle_proc, "idle", idle_thread_entry, NULL, false, 0);
    if (!idle) panic("Failed to create idle thread!");

    process_t* kproc = process_create("kproc", active_tty);
    if (!kproc) panic("Failed to create kernel main process!");

    // Wrap current context into a thread so it can be preempted and resumed
    cur = thread_create_bootstrap(kproc, "kernel_main");
    if (!cur) panic("Failed to bootstrap kernel main thread!");

    // Use the boot stack for kernel_main to keep the current execution stack valid
    // The boot stack is 32 KiB, we treat the top 16 KiB as the kernel stack
    extern char KERNEL_STACK_TOP;
    cur->kstack = (void *)((uintptr_t)&KERNEL_STACK_TOP - KERNEL_STACK_SIZE);

    avl_init(&sleep_tree, sleep_cmp);
    irq_register(INT_DEVICE_NOT_AVAILABLE, fpu_nm_handler);
    irq_user_fault(sched_fault);

    // Allocate the per CPU scheduler stack
    sched_stack = kmalloc(KERNEL_STACK_SIZE);
    if (!sched_stack) panic("Failed to allocate scheduler stack!");
    sched_stack_top = (uint64_t)sched_stack + KERNEL_STACK_SIZE;
    LOGF("[SCHED] Scheduler stack allocated at 0x%lx\n", sched_stack_top);

    sched_on = true;
    LOGF("[SCHED] Scheduler initialized and enabled.\n");
}

/*
 * sched_active - Returns whether the scheduler is initialized and enabled
 */
bool sched_active(void) {
    return sched_on;
}

/*
 * sched_in_interrupt - True inside an interrupt or exception handler
 */
bool sched_in_interrupt(void) {
    if (!sched_stack_top) return false;
    uint64_t sp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
    return sp < sched_stack_top && sp >= sched_stack_top - KERNEL_STACK_SIZE;
}

/*
 * sched_next_wake - Returns the timestamp of the next sleeping thread to wake up, or UINT64_MAX if none
 */
uint64_t sched_next_wake(void) {
    avl_node_t *mn = avl_min(&sleep_tree);
    if (!mn) return UINT64_MAX;
    return AVL_ENTRY(mn, thread_t, sleep_node)->wake_at;
}

/*
 * sched_cpu_usage - Returns total and idle tick counts for CPU usage calculation
 */
void sched_cpu_usage(uint64_t *out_idle, uint64_t *out_total) {
    *out_idle  = ticks_idle;
    *out_total = ticks_total;
}

/*
 * sched_add - Adds a thread to the scheduler's ready queue
 */
void sched_add(thread_t* thread) {
    if (!thread) return;

    if (thread->state == T_DEAD) {
        sched_add_dead(thread);
        return;
    }

    thread->state = T_READY;
    thread->rnext = NULL;

    if (!rq_head) {
        rq_head = thread;
        rq_tail = thread;
    } else {
        rq_tail->rnext = thread;
        rq_tail = thread;
    }
}

/*
 * sched_add_sleep - Inserts a thread into the AVL sleep tree
 */
static void sched_add_sleep(thread_t* thread) {
    if (!thread) return;
    thread->rnext = NULL;
    avl_insert(&sleep_tree, &thread->sleep_node);
}

/*
 * sched_add_dead - Adds a thread to the dead queue to be reaped
 */
static void sched_add_dead(thread_t* thread) {
    if (!thread) return;

    thread->rnext = dead_head;
    dead_head = thread;
}

/*
 * drop_from - Unlinks every thread of proc from an rnext list, returns the list's new tail
 */
static thread_t* drop_from(thread_t** head, process_t* proc) {
    thread_t* tail = NULL;
    for (thread_t** link = head; *link; ) {
        if ((*link)->process == proc) {
            *link = (*link)->rnext;
        } else {
            tail = *link;
            link = &(*link)->rnext;
        }
    }
    return tail;
}

/*
 * sched_drop_proc - Removes all threads belonging to a process from all scheduler queues
 */
void sched_drop_proc(process_t* proc) {
    if (!proc) return;

    bool iflag = intr_save();

    rq_tail = drop_from(&rq_head, proc);
    drop_from(&dead_head, proc);

    // Remove from sleep tree
    avl_node_t* sn = avl_min(&sleep_tree);
    while (sn) {
        thread_t* t = AVL_ENTRY(sn, thread_t, sleep_node);
        avl_node_t* next_sn = avl_next(sn);
        if (t->process == proc)
            avl_remove(&sleep_tree, sn);
        sn = next_sn;
    }

    intr_restore(iflag);
}

/*
 * sched_schedule - Picks the next thread to run and performs context switch
 */
cpu_context_t* sched_schedule(cpu_context_t* ctx) {
    if (!sched_on) return ctx;

    uint64_t now = get_uptime_ms();

    // Charge the time since the last switch to whoever was running
    uint64_t now_ns = get_uptime_ns();
    if (last_switch_ns) {
        uint64_t ran = now_ns - last_switch_ns;
        ticks_total += ran;
        if (cur == idle) ticks_idle += ran;
    }
    last_switch_ns = now_ns;

    if (cur) {
        // Copy the cpu_context_t from wherever ISR.S built it into the embedded field in the thread struct
        // From this point the kstack is no longer referenced by any live pointer, so thread_destroy may free it freely.
        cur->context = *ctx;
        cur->fs_base = read_msr(MSR_FS_BASE);

        if (cur->state == T_RUNNING) {
            cur->state = T_READY;
            if (cur != idle) {
                sched_add(cur);
            }
        } else if (cur->state == T_SLEEPING) {
            sched_add_sleep(cur);
        } else if (cur->state == T_DEAD) {
            sched_add_dead(cur);
        }
    }

    // Check the sleep tree for any threads that need to be woken up
    avl_node_t* sn = avl_min(&sleep_tree);
    while (sn) {
        thread_t* sleeper = AVL_ENTRY(sn, thread_t, sleep_node);
        if (sleeper->wake_at > now) break;
        avl_node_t* next_sn = avl_next(sn);
        avl_remove(&sleep_tree, sn);
        sched_add(sleeper);
        sn = next_sn;
    }

    process_t* old_proc = cur ? cur->process : NULL;

    // If there are no ready threads, run the idle thread
    while (dead_head) {
        thread_t* thread = dead_head;
        dead_head = thread->rnext;

        process_t* proc = thread->process;

        if (proc) {
            if (proc->threads == thread) {
                proc->threads = thread->next;
            } else {
                thread_t* curr = proc->threads;
                while (curr && curr->next != thread) {
                    curr = curr->next;
                }
                if (curr) {
                    curr->next = thread->next;
                }
            }
        }

        if (thread == cur) {
            cur = NULL;
        }
        if (thread == fpu_owner) {
            fpu_owner = NULL;
        }

        thread_destroy(thread);

        // We protect PID 1 (Idle) and PID 2 (Kernel Main)
        if (proc && proc->threads == NULL && proc->pid > 2) {
            if (proc == old_proc) {
                old_proc = NULL;
            }
            if (proc->tty) {
                char term_msg[128];
                int len = ksnprintf(term_msg, sizeof(term_msg),
                                   "\n[Process %s (PID %u) has terminated]\n",
                                   proc->name, proc->pid);
                tty_write(proc->tty, term_msg, (size_t)len);
            }
            process_destroy(proc);
        }
    }

    // Closed TTYs can go now
    tty_reap();

    thread_t* nxt = NULL;
    while (rq_head) {
        nxt = rq_head;
        rq_head = nxt->rnext;
        if (!rq_head) {
            rq_tail = NULL;
        }
        nxt->rnext = NULL;

        if (nxt->state == T_DEAD) {
            sched_add_dead(nxt);
            nxt = NULL;
        } else {
            break;
        }
    }

    if (!nxt) {
        nxt = idle;
    }

    // Only switch VMM if address space actually changed
    if (old_proc != nxt->process) {
        if (nxt->process && nxt->process->vmm) {
            vmm_switch(nxt->process->vmm);
        } else {
            // Fallback to kernel VMM if next thread has no process or no VMM
            vmm_switch(NULL);
        }
    }

    cur = nxt;
    cur->state = T_RUNNING;

    timer_arm_next(cur == idle);

    // fpu_nm_handler will lazily restore state on first use
    if (cur == fpu_owner) __asm__ volatile("clts" ::: "memory");
    else set_cr0_ts();

    if (cur->kstack) {
        uint64_t stack_top = (uint64_t)cur->kstack + KERNEL_STACK_SIZE;
        tss_set_rsp0(stack_top);

        // Update local CPU structure for syscall entries
        cpu_local.kernel_stack = stack_top;
    }

    write_msr(MSR_FS_BASE, cur->fs_base);

    /*
     * Author's Note:
     * Return the embedded context struct. ISR.S does mov rsp, rax and uses it as a staging area
     * for the pop/iretq sequence, iretq then restores the real RSP from context.iret_rsp
     */
    return &cur->context;
}

/*
 * sched_yield - Voluntarily gives up the remaining time slice
 */
void sched_yield(void) {
    if (!sched_on) return;
    __asm__ volatile("int $32");
}

/*
 * sched_current - Returns the currently running thread
 */
thread_t* sched_current(void) {
    return cur;
}

/*
 * sched_sleep - Puts the current thread to sleep for X ms
 */
void sched_sleep(uint64_t ms) {
    if (!cur || !sched_on) return;

    bool iflag = intr_save();
    uint64_t now = get_uptime_ms();
    cur->state = T_SLEEPING;
    cur->wake_at = ms > UINT64_MAX - now ? UINT64_MAX : now + ms; // a huge ms means forever, not "wrap around to now"

    sched_yield();
    intr_restore(iflag);
}

/*
 * sched_exit - Terminates the current thread
 */
void sched_exit(void) {
    if (!cur) return;

    bool iflag = intr_save();
    cur->state = T_DEAD;
    LOGF("[SCHED] Thread '%s' (TID: %u) exited.\n", cur->name, cur->tid);

    proc_hdr_update(cur->process);

    sched_yield();

    // the scheduler will never reschedule a T_DEAD thread
    intr_restore(iflag);
    __builtin_unreachable();
}

#else // !GATA_CAP_THREADS

// No scheduler. interrupts.c's fault handler and timers.c's tick call into a few of these
// unconditionally (even before process_init()/sched_init() in a full build), and xhci.c has a "no
// scheduler" fallback gated on sched_active(). All of it works as long as these symbols exist and
// say there's no scheduler.

// ISR.S reads this directly to decide whether to switch onto the per-CPU scheduler stack before
// dispatching. 0 means stay on the current stack, which is right here since sched_init() (the only
// thing that sets it) never runs.
uint64_t sched_stack_top = 0;

bool sched_active(void) { return false; }
thread_t* sched_current(void) { return NULL; }
cpu_context_t* sched_schedule(cpu_context_t* current_context) { return current_context; }
void sched_yield(void) { }
void sched_sleep(uint64_t ms) { (void)ms; }
uint64_t sched_next_wake(void) { return UINT64_MAX; }
void sched_add(thread_t* thread) { (void)thread; }

#endif // GATA_CAP_THREADS

# Chapter 16: Architecture, Pawstack and Beyond

Welcome to the last chapter! If you have read all the way from the first serial byte to the spinning donut, **thank you**. Truly, from the bottom of my heart. That is a long way to walk with someone. I hope it was worth it for you, and if it wasn't, send me a DM about it. I'd love to hear your thoughts.

This chapter is a little different from the others. There is almost no new kernel code in it. Instead, we step back and look at GatOS from the outside - how it was (is?) tested, how it was shaped to sit under a compiler, what sits on top of it, and where it goes next. Most of it is about ideas. You can relax a bit this time.

It is also where I pay my debts. Back in Chapter 0, I made you a deal that once the project was done, we would hold the roadmap up against the real thing and see how far off I was. A deal is a deal, so we will do exactly that, line by line, no matter how embarrassing it gets.

>[!NOTE]
>The code for this chapter lives in [`tests/`](/src/tests/) on the `next` branch, and in [`caps.h`](https://github.com/ApparentlyPlus/GatOS/blob/appa-template/src/kernel/caps.h) on the `appa-template` branch. Gata, libgata and Appa live in their own repositories, which you can find in the project README.

## Testing GatOS

Many chapters in this book end with "and here is how I checked it". So let's see where those checks actually run.

GatOS has a second build profile, called the **test build**. Building with `python run.py all test` adds `-DTEST_BUILD`, which swaps `kernel_main` for a different entry point, `kernel_test`. It brings the kernel up in the same order as a normal boot, then runs ten test suites against the live subsystems instead of starting the demos:

```
 boot           pmm            vmm            slab           heap
 spinlock       timers         input          tty            multitasking
```

That comes to 347 tests, each printing one line over serial. A test is just a function that returns `true` or `false`, with a couple of macros to make failures readable:

```c
static bool t_rdmsr_safe(void) {
    uint64_t efer = 0;
    TEST_ASSERT(rdmsr_safe(MSR_EFER, &efer));
    TEST_ASSERT(efer & EFER_LMA);
    return true;
}
```

If an assertion fails, it logs the condition and the line number. The suite then moves on to the next test. With `headless timeout=200s`, we run the whole thing without a window, and QEMU is killed if something hangs (which makes it usable from a script).

The tests run inside the kernel itself, with no host machine to fall back on. That matters a lot. A test for the scheduler really does create threads and really does preempt them. A bug in the context switch shows up as a crash in the test build, instead of a wrong number on someone's screen.

One lesson from writing this book that I'd like to pass on to you is that you should run the tests on more than one kind of CPU. QEMU has two very different ways of running a guest. Its emulator (TCG) translates every instruction in software, while KVM runs the guest directly on the real CPU. They disagree more often than you would expect.

`run.py` always uses the emulator, with the `kvm64` CPU model (despite the name, that is just a list of features, not KVM itself). On a Linux host, adding `-enable-kvm -cpu host` to its QEMU command line gets you the real CPU instead. That is how the dashboard's 50% idle bug from Chapter 14 finally showed itself, since the emulated `kvm64` has no TSC-deadline timer.

In the last chapter, reading an MSR that does not exist raised `#GP` under KVM, but returned 0 under the emulator.

On top of that, every push to `main` builds and tests GatOS on Linux, macOS and Windows. A change that breaks the toolchain on one of them gets caught right away.

## The Kernel as an API

Way back in Chapter 0, I said GatOS is not really meant to be an operating system in the way Linux or Windows are. It is meant to be an **API**, the layer something else is built on. Now that the whole kernel exists, we can see what that means in practice.

Every subsystem in GatOS is a header, a handful of functions and a set of status codes. The PMM gives out frames through `pmm_alloc` and reports `PMM_ERR_OOM` when it runs out. The VMM maps ranges through `vmm_alloc` and `vmm_alloc_at`. The scheduler takes threads through `sched_add`. Nothing above a subsystem reaches into its internals:

```
 ┌───────────────────────────────────────────────────────────────┐
 │  user programs, ulibc                                   C15   │
 ├───────────────────────────────────────────────────────────────┤
 │  processes, threads, the scheduler                      C14   │
 │  the console, TTYs, the dashboard                       C13   │
 │  PCI, xHCI, USB keyboards                               C12   │
 │  system calls, keyboard input                           C11   │
 │  ACPI, APIC, timers                                     C10   │
 ├───────────────────────────────────────────────────────────────┤
 │  GDT, CPU features, the kernel heap                      C9   │
 │  the VMM                                                 C8   │
 │  the PMM, the slab                                       C7   │
 │  interrupts, panics, spinlocks                           C6   │
 ├───────────────────────────────────────────────────────────────┤
 │  the physmap, early C, long mode, the build          C1 to C5 │
 └───────────────────────────────────────────────────────────────┘
                          the hardware
```

Each layer only talks to the ones below it, through their headers. This means any one of them can be replaced without the others noticing. A better heap only has to keep `kmalloc` and `kfree` working. A different scheduler only has to keep `sched_add`, `sched_yield` and the sleep calls. This is not an accident, since it is exactly what something sitting *above* the kernel needs - a fixed set of functions it can call, no matter how they are implemented underneath.

That something is Pawstack.

## The Upper Stack

So far, GatOS has been the whole story. In Pawstack, it is the bottom layer. Let's go through what sits on top of it, one piece at a time.

### Gata in a Page

**Gata** is the language programs are written in. It is meant to feel like a language you already know, with classes, generics, tagged unions and real error handling, while never doing anything a kernel cannot afford (there is no garbage collector, for example).

The one idea worth knowing for this chapter is the **realm**. A Gata program says which of its parts run in the kernel and which run in ring 3:

```gata
import Console;

realm kernel {
    entry func Main() {
        Console.PrintLine("Hello from the kernel!");
    }
}

realm userspace {
    foreground process App {
        thread Main {
            entry func Run() {
                Console.PrintLine("Hello from userspace!");
            }
        }
    }
}
```

The kernel realm has an entry function that runs at boot, right where GatOS's own `kernel_main` would. The userspace realm declares processes and threads, which map directly onto the processes and threads from Chapter 14.

### Appa

**Appa** is the compiler. It does not produce machine code itself. Instead, it turns a Gata program into C, then hands that C to the same GCC that builds GatOS:

```
  main.g ──► lex, parse, type check ──► lower ──► emit C
                                                     │
          ┌──────────────────────────────────────────┘
          ▼
   kmain.c      the kernel realm, plus the boot code
   uproc.c      the userspace realm
   umain.c      uapps, which creates the processes and threads
          │
          ▼
   copy the GatOS template ──► drop the files in ──► compile ──► link ──► GRUB ──► ISO
```

The three files on the left should look familiar. `uproc.c` is caught by the `*uproc*` pattern in the linker script and lands at `0x400000`. `umain.c` is kernel code that hands user addresses to `thread_create`. Everything we saw in the last chapter, from the outside, was really this pipeline.

Running `appa build` in a project directory does all of it. A few seconds later, there is a bootable ISO.

### One Call, Two Lowerings

Here is the interesting part. In the example above, both realms call `Console.PrintLine`. But printing in the kernel and printing in ring 3 are completely different things. The kernel can write to a TTY directly. A user program has to make a system call.

So how does one Gata function do both?

The answer is a small file we carry in every project, the **environment**. It defines a few dozen low level functions, all named `_env_` something, once for each realm. Here is `_env_write`, the function every print ends up in, from the GatOS environment:

```c
// kernel realm
static inline void _env_write(const char* d, int n) {
    tty_t* t = active_tty;
    if (sched_active()) {
        thread_t* cur = sched_current();
        if (cur && cur->process && cur->process->tty) t = cur->process->tty;
    }
    if (t) tty_write(t, d, (size_t)n);
}

// userspace realm
static inline void _env_write(const char* d, int n) {
    if (d && n > 0) syscall_write(d, (size_t)n);
}
```

(The real kernel version also handles serial only builds and builds without threads, which I left out here.)

The kernel version finds the right TTY and calls `tty_write`, the function from Chapter 13. The user version calls `syscall_write`. From there, the bytes take exactly the path we traced in the last chapter. `Console.PrintLine` itself has no idea which one it is calling. Appa compiles it twice (once into each realm), and each copy picks up its own `_env_write`.

### libgata

**libgata** is Gata's standard library, the equivalent of `ulibc` one level up. It has 27 modules (strings, lists, maps, math, time, locks and atomics, console input and output) in around 7,200 lines of Gata.

Almost none of it knows about GatOS. Every module is written in plain Gata on top of the `_env_` functions. This means porting Pawstack to a different kernel would mean rewriting one environment file. Nothing in the library would change. In fact, there already is a second environment, for running Gata programs as normal programs on Linux or macOS. It maps `_env_write` onto the C library's `fwrite` to standard output. The exact same library runs there too.

The list of `_env_` functions is short, and it spans memory, console input and output, a few TTY controls, yield, sleep, exit, the clock, power, and creating processes and threads. It is also the *complete* list of ways libgata can touch the machine. There is no hidden call to page tables, ports or physical memory. Remember the first key principle from Chapter 0, "Gata always sees the high-level API"? This is what it looks like in practice. The floor is also the ceiling.

There is exactly one way past it, and it is like that on purpose. A Gata program can drop into a `native { }` block and call C directly. On GatOS, that reaches whatever GatOS implements. It is the escape hatch for the one-off C call that does not deserve a row of its own, and like every escape hatch, you are on your own once you go through it.

### The Template and the Capability Gates

There is one problem left. GatOS has a lot in it, like a scheduler, TTYs, a dashboard and a USB stack. A Gata program that prints one line does not need any of that. Why should its image carry it?

Appa ships its own copy of GatOS, on the `appa-template` branch. It is the same kernel, with every subsystem wrapped in `#ifdef`s like this one:

```c
// Dead weight without a heap to manage, see GATA_CAP_MEM in caps.h.
#ifdef GATA_CAP_MEM
...
#endif // GATA_CAP_MEM
```

While compiling, Appa walks every function reachable from the program's entry points and looks at what it actually uses. Does it allocate? Does it read input? Does it declare any processes or threads? Does it read the clock? From the answers, it passes **capability** macros down to GCC, like `-DGATA_CAP_MEM` or `-DGATA_CAP_THREADS`. The kernel then only includes the subsystems those macros switch on.

Capabilities are not independent, though. Threads need the scheduler, the scheduler needs a timer interrupt, and the timer needs the APIC, which maps its registers through the VMM. So [`caps.h`](https://github.com/ApparentlyPlus/GatOS/blob/appa-template/src/kernel/caps.h) adds whatever a capability implies, before anything else is compiled:

```
   THREADS ─────► INPUT ──────┐
      │                       ▼
      │             the interrupt subsystem ──► MEM
      │              (ACPI, APIC, timers)        ▲
      │                       ▲                  │
      │           TIME ───────┘                  │
      └──────────────────────────────────────────┘
```

A few things cannot be inferred, since they are about the machine rather than the program. Those go in the project file, one `.gconf` per project:

```xml
<appa>
    <ProjectName>myos</ProjectName>
    <TargetBackend>GatOS</TargetBackend>
    <BuildMode>Debug</BuildMode>
    <OutputType>Framebuffer</OutputType>
    <KeyboardSupport>Default</KeyboardSupport>
    <CapabilityDiscovery>On</CapabilityDiscovery>
</appa>
```

- `OutputType` picks the framebuffer console or COM1.
- `KeyboardSupport` picks PS/2 only (`Default`), PS/2 plus USB (`External`), or USB with the hotplug thread on top (`Hotplug`), which become the `GATA_KBD_*` macros. 

Chapter 0 promised that "if you don't need USB support, you can configure your Gata Project to drop it entirely". That is this one line. With `Default`, the whole of Chapter 12 (PCI, xHCI, every ring and context) never makes it into the image.

Here is what that buys us, with real builds of the same kernel:

| Build | Capabilities | Debug | Release |
|:------|:-------------|------:|--------:|
| GatOS on `next`, with all its demos | everything | 370 KB | 230 KB |
| The `kitchen` example, with three cooperating threads | mem, input, threads | 194 KB | 218 KB |
| The `appa new` starter project, one line per realm | mem, input, threads | 194 KB | 161 KB |
| A one line kernel only program, on screen | mem | 117 KB | 91 KB |
| The same, printing to serial | mem | 100 KB | 62 KB |

Debug is the default, and builds with no optimization flags at all. Release uses `-O3` and friends, the same flags as `run.py`'s `vfast` profile, which is what the first row's Release number was built with. Every kernel is stripped.

Two of those numbers look wrong, but neither is. The kitchen and the starter project come out at exactly the same size in Debug, because the image is padded out to whole pages, so a few KB of extra code can vanish into the padding (the kitchen really has about 3 KB more code). And the kitchen gets *bigger* in Release, since `-O3` happily inlines and unrolls code to make it faster, and the kitchen has a lot more code to inline than the others.

Either way, a kernel only program on serial is a quarter to a third of the full kernel, and notice what is missing from its capability list. There are no threads, so there is no scheduler, no processes, no syscalls and no user code at all. That is the other promise from Chapter 0, "if you only need kernel-level work, then the entirety of userspace will be stripped out", kept by the same mechanism.

The rules live in three places (`caps.h`, Appa and `run.py`), which all have to agree. A separate CI job builds the template with a list of representative capability sets on every push to `appa-template`. If one of those `#ifdef` seams breaks, it breaks there first.

## The Deal From Chapter 0

Time to settle up. Here is the Chapter 0 roadmap, with what actually happened next to it. I promised to be honest, so the misses are in there too.

### The Core Runtime APIs

These were the "foundation of the core project", the things libgata should support no matter what:

| Chapter 0 promised | What happened | Verdict |
|:-------------------|:--------------|:-------:|
| Write text to the console | `Console.Print` and friends, colors and cursor control included. | Kept |
| Read keyboard input | Lines through the TTY, or raw keys, from PS/2 and USB keyboards. | Kept |
| Allocate and release memory, per realm | Automatic, through reference counting. `_env_alloc` is `kmalloc` in the kernel and `malloc` in ring 3. | Kept |
| Expose CPU information | The kernel knows everything (Chapter 9), and the dashboard shows it. Gata cannot ask. | Missed |
| Start a new thread | Threads are declared inside processes and start at boot. There is no spawning one at runtime. | Half |
| Wait for a thread to finish | No join. An `AtomicInt` and `Sys.Yield` get you there, but that is a workaround, not an API. | Missed |
| Pause execution | `Sys.Sleep`, which really sleeps (Chapter 14), instead of spinning. | Kept |
| Concurrent userland processes | Every `process` gets its own address space and its own TTY. | Kept |
| Manage processes (start, kill) | Starting is declarative, like threads. A thread can end itself with `Sys.Exit`, and the user can Alt+F4 a process, but no program can kill another. | Half |

Six out of nine, counting the halves. That is roughly the grade I would expect on an exam I studied for the night before, which, considering how this book was written, sounds about right.

To be fair to myself, a few things showed up that were never on the list. There is a monotonic clock (`Time`), shutting down and rebooting the machine (`Sys.Shutdown`, `Sys.Reboot`), locks and atomics (`Sync`), and a whole collections library. 

The misses also have something in common, and it's that almost all of the kernel side already exists. `cpu_get_info` knows the CPU, `thread_create` can start a thread whenever it is called, and Alt+F4 already tears a process down. They are each waiting for an `_env_` function and a libgata wrapper. The real gap is waiting for a thread, since the scheduler has no way to sleep until another thread finishes. That one needs a small wait queue in the kernel first. They are all on the list at the end of this chapter.

### The Extended Runtime

The "later" list was filesystems, networking, peripherals (audio, mouse, keyboard, camera) and graphics. Of those, one made it into the core, and that was the keyboard. It even ended up with two drivers where none were promised. 

Everything else is still "later", but that was always the plan, and Chapter 0 even said so. Phase 1 was core I/O, memory and threading, phase 2 filesystems and networking, phase 3 sound and graphics. Phase 1 is done, and the rest of this chapter tackles the future for phases 2 and 3.

### The Key Principles

* **"Gata always sees the high-level API."** Kept. The `_env_` floor is the only way down for libgata, and it contains nothing lower level than "allocate" or "write". A program *can* reach past it with `native { }`, but it has to write the C itself and say so out loud.
* **"Anything that can be written in Gata should be."** Kept where it counts. libgata is all Gata, on top of that floor. The kernel still carries some policy (the dashboard and the hotkeys), and the GatOS 3.0 plan below is mostly about pushing exactly that out into Gata.
* **"Incremental expansion."** Kept, as you just saw. Phase 1 shipped, and nothing in it has to be torn down for phase 2.
* **"Different schedulers, memory managers, or graphics backends can be added later. All kernel tweaks will be handled through Appa."** Half kept. Every kernel tweak does go through Appa, either inferred from the program or set in the `.gconf`. But today a tweak can only *remove* a subsystem, not *swap* it for another. Every subsystem does hide behind its header (as we saw at the start of this chapter), so the plumbing for a `<Scheduler>` field is easy. Knowing that the second scheduler is actually *correct* is the hard part, and it is one of the reasons GatOS 3.0 looks the way it does.

### The Modularity Promises

Both of them were kept, word for word, and you already saw it. Userspace disappears from kernel only builds, and USB disappears with `KeyboardSupport` set to `Default`.

### The Thesis Demo, and Beyond

The thesis promised "a working demo of Pawstack with minimal functionality to showcase (I/O, memory, basic syscalls, scheduling and userspace)". All five are in, and all of them are reachable from Gata. The demo turned out a little less minimal than planned (there are twelve system calls, two keyboard drivers, a dashboard and a spinning donut), but nobody ever failed a thesis for overdelivering. I hope.

After that, I said I would "expand GatOS's modularity and eventually port it to other architectures". Modularity got its expansion with the capability gates. The port has not happened, and Chapter 0 already told you why. It was "not for now". We will look at what it would take below.

So, how far off was I? On the core, not far at all. On the extended runtime, as far off as I said I would be. And on the principles, closer than I expected, which is the part I am proudest of. A roadmap that survives sixteen chapters of contact with real hardware is a rare thing. 

You owe me a drink for being an awesome software architect.

## What Grows Without a Chapter

From here on, GatOS will keep changing, but most of those changes will not get a chapter. The architecture of this version is done. What is left in it is mostly three kinds of work:

* **New drivers**, like a disk controller or a network card. They plug in the way xHCI did, over PCI. To the rest of the kernel, each one is just one more header.
* **Better versions of existing subsystems**, like a faster heap or a smarter scheduler. As long as they keep their functions and status codes, nothing above them needs to know.
* **Bugs.** There will be more of them, as every chapter of this book has shown.

None of that changes how GatOS fits together. Documenting every driver would turn this book into a hardware manual. So we stop the book here, even though the kernel keeps going. 

The one thing that *does* change how GatOS fits together is a hypothetical GatOS 3.0, and that gets a proper look at the end of this chapter.

## Looking Back

Before we look forward, let's take a moment to see how far we came. Here is the whole book, one line per chapter:

| Chapter | What it gave us |
|:--------|:----------------|
| C0 | A plan, and a deal to check it at the end |
| C1 | A cross compiler, a build script and a bootable ISO |
| C2 | The ideas behind pages, page tables and virtual memory |
| C3 | Long mode, and a first page table, in assembly |
| C4 | C code, serial output and the multiboot information |
| C5 | The physmap, so the kernel can touch any physical byte |
| C6 | Interrupts, a panic screen and spinlocks |
| C7 | The PMM and the slab, for physical memory |
| C8 | The VMM, for virtual memory |
| C9 | The GDT, CPU feature detection and the kernel heap |
| C10 | ACPI, the APIC and timers |
| C11 | System calls and keyboard input |
| C12 | PCI and USB keyboards through xHCI |
| C13 | A real console, TTYs and the dashboard |
| C14 | Processes, threads and a scheduler |
| C15 | User programs, a C library and a spinning donut |
| C16 | The verdict on that plan, and what comes after it |

That is about 18,000 lines of kernel code (not counting the font, the printf and the math library we borrowed), another 5,800 lines of tests, and about 155,000 words explaining all of it.

The number I find most interesting, though, is not any of those.

Almost every chapter of this book found bugs in code that already worked. None of them showed up in normal use. They showed up when I sat down to explain, line by line, why the code was correct, only to find that it was not.

If there is one thing I would recommend to anyone building something like this, it is that. Write it down as if someone else will read it. Someone will, and it might be you.

## Venturing Onward

So what comes next? Let's start with the major pieces, meaning the big subsystems GatOS is still missing. Each of them already has a foundation in what we built, so we will go through them one at a time. After that, in GatOS 3.0, we will look at the shape they all fit into, which is the more interesting question.

### Filesystems

Filesystems are the obvious one. They need a disk driver first, and the xHCI chapter already did most of the hard part (finding a device over PCI, mapping its registers and talking to it through rings in memory). AHCI (the controller interface for SATA disks) and NVMe (the one for fast SSDs) both work that way.

On top of a disk driver, we would put a small VFS layer, a common interface every filesystem implements. Then come the filesystems themselves. FAT goes first, since it is simple and every machine can read it, then exFAT, ext4 and NTFS. A filesystem also brings back the loader we skipped in the last chapter. Once programs can live on a disk, GatOS can read an ELF file and build a process from it, the way Linux does.

### Networking

Networking follows the same pattern. A network card is one more PCI device with rings in memory (the virtio network card QEMU emulates is a good first target). Above it sits a protocol stack (Ethernet, ARP, IP, UDP, then TCP) and a socket interface as system calls.

### SMP

SMP, running on more than one core, is closer than it looks in some places, and further in others. The good news is that the APIC chapter already brings up the local APIC, which is also how the other cores get woken up (with an INIT and two startup IPIs). The kernel reaches `cpu_local` through `GS`, so every core can have its own, every core has its own LAPIC timer, and every spinlock already disables interrupts while held. The bad news is that the scheduler and the allocators were built on the assumption that "interrupts off" means "nobody else is running", and that assumption is everywhere. That is why SMP is not a feature we add on top. It is a complete GatOS 3.0 rebuild.

### Swap and Copy on Write

Two classic pieces of virtual memory are still missing, and both were left as notes at the bottom of [`vmm.h`](/src/kernel/memory/vmm.h) back in Chapter 8. **Swap** moves pages nobody has touched in a while out to disk, and brings them back on a page fault, so that programs can use more memory than the machine has. It needs the disk driver from the filesystem section first. **Copy on write** lets two processes share pages until one of them writes, at which point the fault handler gives the writer a private copy. It only matters once a process can clone itself, which GatOS processes cannot do yet. Both of them are page fault tricks, and the lazy allocation path from Chapter 8 is already half the plumbing. The other half is knowing how many address spaces share a frame, which the PMM cannot tell us today. That is one of the reasons it gets rebuilt in GatOS 3.0.

### Hardening

GatOS protects user programs from each other and from the kernel quite well by now, with NX, W^X for user mappings, SMEP, SMAP and every user pointer checked before use. The kernel does not protect itself nearly as well. The kernel image and the physmap are mapped writable and executable, all of them. A kernel bug that scribbles over memory can scribble over the kernel's own code, and an attacker who can write anywhere can also run what they wrote.

We could takt the W^X rule we already enforce for programs, but turn it inward. `.text` should be read-only and executable, `.rodata` read-only, and `.data`, `.bss` and the physmap writable but never executable. The linker script already lines the sections up on page boundaries, which helps, but the kernel's address space was built once, in one go, in Chapter 5, and it deserves better than a patch. It gets rebuilt in GatOS 3.0, with guard pages under every kernel stack (the IST stacks from Chapter 9 still have none) and, eventually, KASLR, which loads the kernel at a random address on every boot.

### Other Architectures

Chapter 0 said an ARM port was "not for now". It is still not for now, but I don't think you guys realize how hard that would be. Everything in `src/arch/x86_64` would have to be rewritten, including the boot code, the page tables, the GDT, the IDT and the interrupt stubs, the syscall entry and the context switch. So would every driver for hardware ARM machines simply do not have, like the PIC, the APIC, the PIT, the HPET and PS/2.

What would survive is everything built on top of those, with some major tweaks. That means the PMM, the slab, the heap, the TTYs, the console, the scheduler's logic and most of the VMM, which keeps its own flags instead of x86 page bits for exactly this reason (Chapter 8). Above the kernel, nothing changes at all. libgata only sees the `_env_` floor. A Gata program written today would run on an ARM GatOS without a single change (unless it brought its own `native` C along), which is the whole point of the floor.

### Peripherals and Graphics

The rest of the Chapter 0 wishlist was peripherals and graphics. Audio is one more PCI device with rings in memory (Intel HD Audio, or virtio-sound on QEMU), a camera is one more USB class (USB Video Class) on top of the xHCI driver, and the mouse belongs with graphics.

Graphics is the big one. We'd need a windowed desktop, the mouse, a GPU driver and video. Those all depend on each other, so they get the whole GatOS 3.0 section below.

### How They Plug In

Every one of these connects to Pawstack the same way. We give a new subsystem a capability gate, so programs that do not use it do not pay for it. Then we add a few new `_env_` functions to the environment file, with a libgata module on top of them (a `File` module, a `Socket` module).

Appa itself does not change at all. The compiler only ever sees the environment. To a Gata programmer, a whole new part of the kernel shows up as one more `import`.

## GatOS 3.0

That brings us to the next, hypothetical milestone. Everything in the last section is a *piece*, and pieces alone do not make the vision from Chapter 0. You could bolt a FAT driver, a network stack and a mouse onto GatOS 2.x, and you would get a bigger kernel with the same problems. So before the list of what goes in, let's look at what holds GatOS back today, and be honest about what has to go.

### The Four Walls

Go back over the scorecard, and every miss and every half has one of four causes. None of them are bugs. They are decisions that were right for a thesis demo, and that stop being right the moment Pawstack wants to be more than that.

1. **The world is frozen at compile time.** Every process and every thread is declared in the source, created at boot and baked into the image. There is no disk to load a program from, no way to start a thread later, and no way to wait for one. Three of the four misses on the scorecard live here.
2. **The kernel holds policy.** The dashboard, Alt+Tab, Alt+F4, the console and which TTY is on screen are all decided in C, inside ring 0. Chapter 0 said "anything that can be written in Gata should be written in Gata". Today, a fair amount of what could be, is not.
3. **Subsystems can be removed, but not replaced.** The capability gates switch whole parts of the kernel off. They cannot pick between two schedulers or two heaps. That is the "half kept" on the modularity principle.
4. **The kernel trusts every program.** Any program can call `SYS_POWEROFF`, and the kernel's own code is writable. That is perfectly reasonable when you compiled every program on the machine yourself. It stops being reasonable the day wall 1 comes down and programs start arriving from a disk.

### Beneath the Walls

There is a fifth problem, and it sits underneath the other four. GatOS 2.x was built to run on one core, and to be *explained*. Both goals shaped the code more than any feature did. One core meant every shortcut that only works with one core was free, so we took them. Being explained meant that, given the choice between the fast design and the one that fits in a chapter, the chapter usually won.

That was the right call for a book. It is, however, a massively wrong foundation for a general purpose OS construction kit, and no amount of features on top will fix it. Bolting SMP, a disk and a desktop onto the current scheduler and allocators would give us a bigger GatOS with the same ceiling. So GatOS 3.0 starts by tearing down the parts that cannot scale, and building them again properly:

| Subsystem | Why it cannot just be patched | What replaces it |
|:----------|:------------------------------|:-----------------|
| **Scheduler** (Chapter 14) | One global run queue in a linked list, and no lock at all. It is safe only because interrupts are off, which stops being true the moment a second core exists. The scheduler even writes `cpu_local` by name, instead of through `GS`. Every thread is equal, so a compositor (the program that draws every window to the screen, more on it below) waits behind a busy loop. | A run queue per core, priority classes, load balancing between cores, and **wait queues** and sleeping mutexes as core primitives, not something each driver invents (the TTY's `tty_block` was the prototype). |
| **Physical memory** (Chapter 7) | The buddy keeps its lists *inside* the free pages, with one byte of bookkeeping per page. There is nowhere to store how many address spaces share a frame, so copy on write, shared surfaces and a page cache all have nothing to stand on. One global lock guards everything. | A **frame database**, with one small record per physical frame (a reference count, flags, an owner), with the buddy on top of it and a per core cache of free pages in front. |
| **Kernel allocators** (Chapters 7 and 9) | Two allocators doing one job. The boundary tag heap was a great teacher, but every `kmalloc` in the kernel goes through one lock and a walk of the bins. | One `kmalloc`, built from slab size classes with per core caches (the way modern kernels do it). Large allocations go straight to the VMM. The boundary tag heap retires with honors. |
| **Kernel address space** (Chapters 5 and 8) | Built once, at boot, with one set of bits for everything. The kernel image and the physmap are writable *and* executable, and MMIO holes are mapped as ordinary cached RAM. | Each kernel section mapped with its own permissions (W^X), a physmap built from the memory map's types (RAM cached, holes not mapped at all), and every device mapped through the VMM with the right cache type. |
| **System call ABI** (Chapter 11) | Twelve numbers, added one at a time as chapters needed them, with `SYS_TTY_CTRL` as a catch-all for everything TTY shaped. Every new feature would mean another number, and permissions have nothing to attach to. | A **handle based** ABI. Threads, processes, channels, surfaces and files all become objects, every process gets a table of handles to them, and each handle carries rights (read, write, wait, kill). Starting, joining and killing are all just operations on handles. |
| **Devices** (Chapters 10 to 12) | Boot calls every driver by name, in order. PCI only knows how to look for one thing (`pci_find_xhci`), and every interrupt is wired by hand. That works for two keyboards. It falls apart at NVMe, virtio-net, virtio-gpu and HD Audio. | A **device model**. Buses are enumerated once into a tree of devices, drivers register what they can handle (by class or by vendor and device ID), and the kernel matches them up and probes them, each with its own MSI-X vectors. |
| **Console, TTYs and input** (Chapters 11 and 13) | Policy, compiled into the kernel (that is wall 2). | User programs, through Pillar 2. The kernel keeps a raw event queue and the crash console. |

That is a lot of the book. Nevertheless, what survives is just as big. The boot path, the GDT, the IDT and the interrupt stubs, the panic screen, ACPI, the APIC and the tickless timer (which is already how modern kernels do it), the syscall entry with SMAP and SMEP, the lazy FPU, the VMM's object model (which gets refcounted frames underneath it, but keeps its shape), the xHCI ring code (which becomes the bottom of a proper USB stack), and the whole test harness remain intact.

Two things make a rebuild this size affordable.

The first is **the floor**. Gata programs only ever see the `_env_` functions. They never see a system call number, a scheduler or an allocator. So we can replace the entire ABI, every allocator and the scheduler underneath, rewrite the environment file to match, and not a single Gata program changes. Not a single line. Chapter 0's third principle promised that "the kernel can be extended or swapped without breaking Gata programs". This is the moment it gets tested for real, and it is the reason the rebuild is a plan and not a fantasy.

The second is **the tests**. Each rebuilt subsystem has to pass the same suite the old one did, before the old one is deleted. That only works if the suites test the *header*, not the insides, and today they mix both (the PMM suite knows about buddy orders, the heap suite knows about boundary tags). So the first commit of GatOS 3.0 is not code at all. It is splitting every suite into a **contract** (what any PMM, any heap, any scheduler must do) and the implementation specific tests, which get thrown away along with the implementation they test. You do not want to rebuild a kernel's foundations without a net, and we spent sixteen chapters weaving one.

### Pillar 1: A Living System

With the foundations rebuilt, the first pillar unfreezes the world.

The new scheduler's wait queues are what make it possible. Every thread gets a wait queue of its own, which it wakes on the way out, and that is **join**. Starting a thread at runtime, killing a process and asking about the CPU become operations on handles in the new ABI, each one an `_env_` function and a few lines of libgata. In Gata, it might read something like this (a sketch, not code that exists):

```gata
let Thread worker = Threads.Start("Crunch");    // a thread declared as "on demand"
worker.Join();                                  // sleeps on worker's wait queue
Console.PrintLine($"done on a {Sys.Cpu().Brand}");
```

The bigger half of the pillar is **loading programs**. A disk driver (NVMe or AHCI, through the device model), a VFS and FAT from the Filesystems section let GatOS read an ELF file and build a process out of it. With the frame database, the loader can map the program's code straight out of the page cache, shared between every process running it. Appa barely has to change. It can already make a build with only a user realm (its `program.c` layout), so it can grow a third output next to the ISO and the hosted binary, a plain program ready to drop onto a disk.

**What it buys.** All four scorecard lines on threads and processes become "Kept", and GatOS stops being a single program that boots. It becomes a system that *runs* programs, which is the actual job description of an operating system. In hindsight, a fairly important line on the CV.

### Pillar 2: Policy Moves Out

The second pillar takes everything the kernel *decides* and hands it to Gata programs, keeping only the *mechanism* underneath. The desktop is the flagship case, and it gets the whole of the next section, but the idea is bigger than the screen.

It needs one new kind of object - **channels**, the first real IPC (inter-process communication) GatOS would have. A channel is a small queue of fixed size messages between two processes, with a wait queue on each end, so a receiver sleeps until a message arrives instead of polling. Bigger data (pixels, file contents) never travels through a channel. It goes into shared pages, which the frame database can finally count properly, and the message only says "look over there". Handles can travel through channels too, which is how one process hands another a surface or a file.

With channels and shared pages, everything we put in the kernel for convenience can move out:

| Lives in the kernel today | Moves to | What the kernel keeps |
|:--------------------------|:---------|:----------------------|
| The dashboard thread | An ordinary Gata program | One handle that can read the process list and CPU times |
| Alt+Tab, Alt+F4, Ctrl+Shift+Esc in `input.c` | A session program (or the compositor) | Raw input events, handed to one process |
| `tty_cycle` and `active_tty` | The same program | Nothing |
| The console's drawing | A terminal program | The crash console, for panics |

**What it buys.** The key principle from Chapter 0, kept in full this time. The kernel gets smaller and easier to trust, every piece of policy becomes something you can rewrite without rebuilding the kernel, and the parts most people want to customize (how things look, which keys do what) become the parts written in the friendliest language in the stack. Two Pawstack users could boot the same kernel into two completely different systems.

A word of caution, so nobody gets carried away. This is *not* a plan to turn GatOS into a microkernel. Drivers, the VMM, the scheduler and the filesystems stay in ring 0, where they are fast and simple. Only the decisions leave, not the machinery.

### Pillar 3: Swappable Subsystems

The third pillar finishes the modularity promise, and the rebuild does most of the work for it. Once every suite is split into a contract, "a different scheduler" stops meaning "a fork of GatOS". It means a second set of files behind the same header that passes the same contract, and the `.gconf` picks one:

```xml
<Scheduler>Priority</Scheduler>     <!-- RoundRobin | Priority -->
<Allocator>Slab</Allocator>         <!-- Slab | Debug -->
```

Appa turns those into macros the same way it does with `KeyboardSupport` today, and the template builds the matching files. A serial kiosk keeps a dead simple round robin, a desktop picks priorities so the compositor never waits, and a `Debug` allocator that fills every freed block with poison and checks it on the next allocation is one line away when something is corrupting memory. Nobody pays for the ones they did not choose.

Capabilities grow the same way. Every new piece from "Venturing Onward" gets a gate of its own, discovered from the program like today's are:

| Capability | Turned on when the program reaches | Implies |
|:-----------|:-----------------------------------|:--------|
| `GATA_CAP_FS` | the `File` module | memory, the device model, a disk driver |
| `GATA_CAP_NET` | the `Socket` module | memory, threads (the stack needs its own), the device model |
| `GATA_CAP_GUI` | a `display process` | threads, input, channels |
| `GATA_CAP_AUDIO` | the `Sound` module | memory, threads, time, the device model |

**What it buys.** The "construction kit" stops being a metaphor. Picking parts becomes the capability set, swapping parts becomes the `.gconf`, and the contracts guarantee the parts fit together. That is the third key principle, kept in full.

### Pillar 4: Earned Trust

The last pillar has to land together with the disk, because the disk is what makes it necessary. The kernel protecting itself is already handled by the rebuilt address space (W^X, no executable physmap, guard pages under every kernel stack). What is left is permissions, and here Pawstack gets to do something most operating systems cannot.

A normal kernel has no idea what a program is going to do, so it has to work it out at runtime, from users, groups and access lists. Appa *already knows*. Capability discovery walks every function a program can reach, so it already knows whether that program can ever print, read a key, open a file or switch the machine off. Today it uses that to decide what goes into the kernel. In 3.0, it would also write that down, as a small **manifest** inside the program's ELF, listing the operations it can reach.

The loader turns that manifest into the rights on the process's first handles, and the new ABI checks rights on every call anyway, so enforcing it costs nothing extra. A text editor whose code never reaches `_env_shutdown` simply never gets a handle that can power off the machine. A program with no manifest at all (say, one built by hand) gets nothing. That is the same default as Chapter 8's flags, which is that forgetting a permission should give you a failure you can debug, never a hole you cannot see.

(Code in `realm kernel` is the kernel, so no manifest can restrain it. That is one more reason for Pillar 2 to move as much as it can out of there.)

**What it buys.** A GatOS that can safely run programs it did not compile itself, with permissions nobody had to write by hand. The compiler's knowledge of the program turns into the kernel's protection against it. Of everything in this chapter, that is the idea that could only exist in Pawstack, because it needs the compiler and the kernel to be built by the same (sleep deprived) person.

### In What Order

A rebuild like this goes wrong when everything is torn down at once. It goes right when there is a working, tested kernel at every step. Roughly:

1. **Contracts first.** Split every test suite. Nothing gets rewritten until its contract exists and the old implementation passes it.
2. **Memory, bottom up.** The frame database, then the new `kmalloc`, then the kernel address space with W^X. Everything else allocates, so this goes first.
3. **The scheduler, and SMP with it.** Per core run queues, wait queues and mutexes, then waking the other cores. Doing SMP *during* the rebuild instead of after it is the whole point. Every lock gets designed for many cores from day one, instead of retrofitted.
4. **The handle ABI and channels**, with the environment file rewritten to match. Every Gata program keeps working, and Pillar 1's runtime threads come for free.
5. **The device model**, with xHCI moved onto it first (it is the driver we know best), then a disk.
6. **Storage, the loader and manifests**, all in the same release. Programs from disk should never exist without permissions, not even for one version.
7. **Policy moves out.** The dashboard first (it is the smallest), then the shortcuts, then the desktop.

After that, the rest of "Venturing Onward" (networking, swap, audio and video) plugs in the way every subsystem does, as a driver on the device model, a capability gate and a libgata module. That is phases 2 and 3 from Chapter 0, arriving on top of a kernel that was rebuilt to carry them.

And the scorecard? Run it again after 3.0, and every line on it reads "Kept", apart from the extended runtime, which by then is a matter of writing drivers rather than redesigning anything. I would like to think Chapter 0's version of me would be happy with that. He would also be horrified at how much of his code ends up in the bin, but he was the one who wrote it in a hurry, so he does not get a vote.

## The Desktop, in Detail

Of everything in Pillar 2, the most interesting design problem is the screen. How do we get from one full screen console at a time to a real windowed desktop, with many programs drawing side by side and a compositor putting them together? Let's look at it properly.

### What Is Baked In Today

Right now, everything about how GatOS looks lives inside the kernel. Let's list what we put there, since it is more than it seems:

* **The console** ([`console.c`](/src/kernel/drivers/console.c)) draws glyphs straight into the framebuffer (only for whichever console belongs to `active_tty`).
* **The TTYs** ([`tty.c`](/src/kernel/drivers/tty.c)) are the windows. Every process gets one, while `active_tty` decides which one is on screen.
* **Switching** is hardcoded. [`input.c`](/src/kernel/drivers/input.c) checks every key press for Alt+Tab (`tty_cycle`), Alt+F4 (`tty_destroy`) and Ctrl+Shift+Esc (`dash_toggle`) before any program sees it.
* **Input** reaches programs as characters. A key press goes through `keycode_to_ascii`, then into the TTY's line discipline. A program only ever reads bytes.
* **The dashboard** is a kernel thread that draws into its own TTY.

Put together, that is a tiny desktop environment, written in C and compiled into the kernel. It has a window manager (`active_tty` and `tty_cycle`), keyboard shortcuts (in `input.c`) and a system monitor (the dashboard). Anyone who wants a different one has to edit the kernel.

That is fine for a console. It does not work for a GUI. Everyone wants their desktop to look different. Some people want floating windows and some want tiling, a kiosk wants a single full screen app, and a game wants every pixel to itself. Baking one of those into the kernel would be choosing for every Pawstack user at once.

### Mechanism, Not Policy

There is an old rule in OS design that fits this perfectly - the kernel should provide **mechanism**, and leave **policy** to programs. The mechanism is "a program can put pixels on the screen and receive key presses". The policy is "windows have title bars, and Alt+Tab switches between them".

Today, GatOS mixes the two. For a GUI, the kernel would only keep the mechanism, as four building blocks:

1. **Surfaces.** A surface is a block of memory a program draws pixels into, plus a width, a height and a format. To the kernel, it is just pages. The VMM can already map the same physical frames into two address spaces (that is what `VM_FLAG_FOREIGN` does for user code in every process), and the frame database from the rebuild keeps count of who still uses them. A surface can be shared between the program that draws it and the program that puts it on screen, without copying.
2. **Input events.** Instead of turning key presses into characters, the kernel would hand out the raw `key_event_t` it already builds (the key code, pressed or released, the modifiers), and later mouse events too. Characters, shortcuts and line editing become a library's job.
3. **The display grant.** Exactly one process, the **compositor**, gets the framebuffer mapped into its address space (write combining, like the console has it now) and receives every input event. It owns the list of windows, where each one sits, which one is on top, and who gets which key. Every pixel on the screen passes through it.
4. **Channels.** Programs and the compositor need a way to talk, with messages like "my surface changed, in this rectangle", "you have the keyboard now" or "the user resized you". Those are the channels from Pillar 2, and the compositor is their biggest customer.

Input follows the same idea. The compositor knows which window is focused, so it is the only one that can decide where a key goes. Here is how one key press would travel, compared with today:

```
 today                                    with a compositor

 keyboard IRQ                             keyboard IRQ
   │                                        │
   ▼                                        ▼
 input.c: Alt+Tab? Alt+F4?                input.c: queue the raw event
   │                                        │
   ▼                                        ▼
 keycode_to_ascii                         compositor process (ring 3)
   │                                        │  decides: a shortcut? which window?
   ▼                                        ▼
 active_tty's line discipline             channel message to the focused app
   │                                        │
   ▼                                        ▼
 the program reads a byte                 the app gets a key event
```

Everything on the right side below the IRQ is a choice someone made in Gata, not in the kernel.

### Windows and Compositing

In a windowed desktop, no program draws to the screen directly. Every app draws into its own surface, at its own size, as if it had a small screen of its own. The compositor is the only one that ever touches the framebuffer. It keeps a list of windows, each with a position and a place in the stack, and builds every frame by painting them from the bottom of the stack to the top:

```
   app surfaces (each in its own memory)          the screen (the compositor's view)

   ┌───────────────┐                              ┌───────────────────────────────────┐
   │ terminal      │ 640x400, at (40, 60)         │  ┌──────────────┐                 │
   └───────────────┘                              │  │ terminal  ┌──┴───────────┐     │
   ┌───────────────┐                              │  │           │ donut        │     │
   │ donut         │ 480x300, at (420, 200)  ──►  │  └───────────┤              │     │
   └───────────────┘                              │              └──────────────┘     │
   ┌───────────────┐                              │  ┌─────────────────────────────┐  │
   │ taskbar       │ 1280x32, at (0, 768)         │  │ taskbar                     │  │
   └───────────────┘                              └──┴─────────────────────────────┴──┘
```

Apps never learn where their window is, or whether anything covers it. That is the compositor's whole job. It is also what makes every desktop policy possible. Floating windows, tiling, a dock, wobbly animations or a single full screen app are all just different ways of choosing positions and stacking order, inside the compositor.

The stacking order also lets the compositor skip work. A part of a window that is covered by another one never needs to be copied, since it would be painted over right away. So when the donut redraws a frame, the compositor only copies the part of its damaged rectangle that is actually visible.

### Events and the Mouse

A windowed desktop without a mouse is not much of one. GatOS does not read a mouse at all yet, but both of the places one could come from are already half there.

The PS/2 controller has two ports. Port 1 is the keyboard, and port 2 is the mouse. [`i8042.c`](/src/kernel/drivers/i8042.c) deliberately leaves port 2 switched off, and the keyboard handler throws away any byte that came from it.

Turning it on takes a controller command (`0xA8`), then a command to the mouse itself (`0xF4`, "start sending data", sent with a `0xD4` prefix so the controller forwards it to port 2). Last, IRQ 12 gets routed through the I/O APIC, the same way Chapter 10 routed IRQ 1.

From then on, every movement arrives as a 3 byte packet. Say we move the mouse 10 pixels left and 5 up, while holding the left button:

```
 byte 0   0x19   0 0 0 1 1 0 0 1
                 │ │ │ │ │ │ │ └─ left button: down
                 │ │ │ │ │ │ └─── right button: up
                 │ │ │ │ │ └───── middle button: up
                 │ │ │ │ └─────── always 1
                 │ │ │ └───────── X is negative
                 │ │ └─────────── Y is positive
                 └─┴───────────── no overflow
 byte 1   0xF6   X movement: -10 (with the sign bit from byte 0)
 byte 2   0x05   Y movement: +5
```

Notice that PS/2 counts Y upwards, while the screen counts it downwards, so the driver flips it. A USB mouse is even simpler. The xHCI driver already looks for "boot protocol" HID devices, and only accepts keyboards (protocol 1). A boot mouse is protocol 2, and its report is a buttons byte followed by signed X and Y bytes, which the driver could diff the same way `usb_kbd_feed` diffs key reports.

Both drivers end in the same place - an **event**. Today, a key press becomes a `key_event_t` and, a few lines later, a character. In a windowed system, we would stop at the event and make it a little more general:

```c
typedef struct {
    uint64_t time_ns;               // from get_uptime_ns, when it happened
    uint8_t  type;                  // key, motion, button or wheel
    uint8_t  modifiers;             // Ctrl, Shift, Alt, like today
    union {
        struct { uint16_t keycode; bool pressed; } key;
        struct { int16_t dx, dy; }               motion;
        struct { uint8_t button; bool pressed; } button;
        struct { int8_t delta; }                 wheel;
    };
} input_event_t;
```

The kernel puts these into one queue, read by the compositor, much like the TTY's input buffer from Chapter 13 (except it holds events instead of characters). The timestamp matters more than it looks. It lets the compositor tell a double click from two single ones, and it lets an app know how old an event is by the time it arrives.

A mouse can send a lot of events. A USB mouse polled at 1000 Hz sends up to a thousand motion events a second, while the screen only updates 60 times. There is no point drawing the pointer 16 times per frame, so the compositor **coalesces** them: it adds up all the motion that arrived since the last frame, and moves the pointer once.

The pointer itself is just one more window, the smallest and topmost one, drawn last on every frame. Moving it damages two tiny rectangles (where it was, and where it is), a few kilobytes of pixels at most.

### Clicks, Focus and Dragging

When a button goes down, the compositor has to work out which window it landed on. That is called **hit testing**, and the stacking order makes it easy: walk the windows from the top of the stack down, and the first one whose rectangle contains the pointer gets the click.

Before passing it on, the compositor subtracts the window's position, so the app receives coordinates relative to its own top left corner. Apps still never learn where they are on screen.

Clicking also decides **focus**. A common policy is "click to focus", where the clicked window moves to the top of the stack and becomes the one that gets keyboard events. Another is "focus follows the mouse". Either way, it is a few lines in the compositor, and the kernel never needs to know which one is in use.

Dragging a window is where this all comes together. Here is what happens when the user grabs a window's title bar and moves it:

1. The button goes down over the title bar. The compositor sees it is a title bar (it drew it), so it does not pass the click to the app. Instead, it starts a **grab**: until the button comes back up, every motion event belongs to the compositor.
2. Every frame, it adds the coalesced motion to the window's position.
3. It damages the window's old rectangle and its new one, and redraws only those.
4. The button comes up, the grab ends, and events go back to normal.

Moving a window changes two regions of the screen at once, the place it left and the place it arrived. Say the donut window (480 by 300) moves 12 pixels to the right in one frame. The damaged area is the union of the two rectangles, 492 by 300, which is about 590 KB of pixels. That is a lot more than a blinking cursor, but still far less than the 4 MB of a full screen.

The app does not redraw anything during all of this. Its surface stays exactly the same. Only its position changes, so the compositor copies the surface to its new spot and repaints the uncovered strip from whatever was underneath. On Linux, this is the difference between an old X11 desktop, where moving a window made every app below it repaint, and a modern compositing one, where apps never notice.

Whether the title bar is drawn by the compositor or by the app is, again, a policy choice. A compositor that draws every title bar looks the same everywhere. One that lets apps draw their own (and only asks them to say "start a move now") lets every app look the way it wants. Both work on top of the same four building blocks.

### What Gets Rewritten

The foundations get rebuilt anyway, as we saw. The console side, though, holds a nice surprise. Very little of it has to go. Most of it moves.

`input.c` keeps reading keyboards, but loses its three hardcoded shortcuts. Those become the compositor's business. `tty_switch` and `tty_cycle` disappear entirely, since the compositor decides what is on screen.

The console survives, but moves to userspace. A terminal window is just a program that draws glyphs into a surface. `console.c` already keeps a backbuffer of cells, tracks which ones are dirty and draws runs of glyphs. If we point its `fb` at a surface instead of the real framebuffer, it becomes a terminal emulator. Its dirty cells turn into exactly the "this rectangle changed" messages the compositor wants.

The dashboard becomes a normal program too, as Pillar 2 already planned. It needs one handle that can read the process list and CPU times, which today it reads straight out of kernel memory.

The TTYs stay, but shrink back to what they are in Unix, a line discipline and an input queue for programs that only want to read and write text. A terminal window would give its program a TTY, the same way a terminal emulator on Linux does.

One piece must not move - the crash console. When the kernel panics, the compositor might be the thing that broke. The panic screen keeps its own direct path to the framebuffer, the way it has one now.

### A Desktop Written in Gata

With those four building blocks in the kernel, a desktop environment is just a Gata program. libgata would grow a module for it, with two halves. The client half lets apps create a surface, draw into it, tell the compositor what changed and read events. The server half lets compositors accept new surfaces, compose them onto the screen and route events.

A very small compositor could look something like this. (This is a sketch of where the API might go, not code that exists today.)

```gata
import Gui;

realm userspace {
    display process Desktop {
        thread Compose {
            entry func Run() {
                let screen = Gui.Screen();
                while (true) {
                    let ev = Gui.NextEvent();
                    match (ev) {
                        case Key(k) {
                            if (k.alt && k.code == Gui.Key.Tab) { Gui.RaiseNext(); }
                            else { Gui.SendToFocused(ev); }
                        }
                        case Damage(win, rect) {
                            screen.Compose(Gui.Windows(), rect);
                        }
                    }
                }
            }
        }
    }
}
```

The `display` keyword would be how a process asks for the display grant, in the same spirit as `foreground` asks for a TTY today. Appa would see it and turn on a `GATA_CAP_GUI` capability. The kernel would then include the surface, event and channel code. A program without a GUI would not pay for any of it.

The important part is what is *not* in the kernel. Alt+Tab is a line in someone's Gata program. Window borders, a taskbar, a tiling layout, animations - all of them would be libraries and programs anyone can write, share or throw away. Two Pawstack users could build two completely different desktops on the same kernel, without touching a line of C.

### How It Scales

A GUI moves a lot more memory than a console. Let's put some numbers on it. A 1280 by 800 screen at 4 bytes per pixel is about 4 MB. Redrawing all of it 60 times a second means writing about 240 MB every second into the framebuffer. That is possible, but wasteful. On slower machines, it is not possible at all.

The console already showed us the way out, which is to only draw what changed. A blinking cursor in a terminal is a few hundred pixels, not 4 MB. So the whole design revolves around **damage**. Every message about a surface carries the rectangle that changed, and the compositor only copies those rectangles. In the common case (one window typing, one clock ticking), a frame is a few kilobytes.

Copies are the next cost. Since surfaces are shared memory, the compositor reads the app's pixels straight out of the app's own pages. The only copy is the final one, into the framebuffer.

To keep the app from drawing into a surface while the compositor is reading it, each window gets two buffers. The app draws into one, sends "commit", and starts on the other, while the compositor reads the first. Nobody ever holds a lock on pixels. They just pass buffers back and forth, like the donut and the console passing a finished frame.

Memory scales well too. An 800 by 600 window is about 1.9 MB per buffer, but with `VM_FLAG_LAZY`, pages nobody has touched yet cost nothing. A big window that is mostly one color costs much less than its size.

Timing is the last piece. Without a real GPU driver, there is no vertical sync signal to tell us when the screen refreshes. The compositor would pace itself with a timer instead, exactly like the donut does with its 16 ms frames.

The next section shows how a GPU driver takes over from that timer.

With SMP, all of this spreads out nicely. The compositor runs on one core while apps draw on the others. Since they only share buffers and short messages, they hardly ever wait for each other. The one thing the scheduler would need is a notion of **priority**, so the compositor gets the CPU the moment input arrives, even when every other core is busy.

### The GPU

Everything so far has the CPU touching every pixel. That is how GatOS works today. GRUB picks a video mode before the kernel even starts (`gfxmode=auto`), hands over a plain block of memory, and the console writes pixels into it one store at a time. There is no way to change the resolution, no signal for when the screen refreshes, and no help from the graphics hardware at all.

A **GPU driver** changes that. The first one would be for **virtio-gpu**, the virtual GPU QEMU emulates. It is a PCI device, and it is driven through rings in memory, much like xHCI. Instead of writing pixels, the driver sends commands. For 2D work, there are only a handful of them:

| Command | What it does |
|:--------|:-------------|
| `RESOURCE_CREATE_2D` | Creates an image on the GPU side, with a size and a format |
| `RESOURCE_ATTACH_BACKING` | Tells the GPU which of our physical pages hold its pixels |
| `SET_SCANOUT` | Picks which image the screen shows |
| `TRANSFER_TO_HOST_2D` | Says "this rectangle of the pages changed" |
| `RESOURCE_FLUSH` | Puts that rectangle on screen |

Look at how well these line up with what we already designed. A resource is a surface. Attaching backing pages means the GPU reads an app's surface straight out of the app's own memory. On our side, there is no copy at all, not even the last one into the framebuffer. A transfer of one rectangle is exactly a damage message. The compositor's job barely changes. It just sends commands where it used to copy pixels.

virtio-gpu also has a separate queue just for the pointer. The compositor uploads the pointer image once, and from then on, moving it is a single `MOVE_CURSOR` command with the new position. The pointer stops costing any pixel writes at all, which is why real desktops use a **hardware cursor** whenever they can.

With a GPU driver, timing gets better too. The driver can tell when the GPU has finished with a frame (through a **fence**, a marker the GPU signals once it gets past a point in the command stream), so the compositor no longer has to guess with a 16 ms timer. And since modes are set by the driver, the resolution can change at runtime, for example when a window is made full screen.

3D is a much bigger step. A real GPU runs programs of its own (shaders), and apps need to send it command buffers full of draw calls.

The kernel's job there is not to understand those commands, but to share the GPU fairly. It gives each process its own GPU memory, checks that a command buffer only touches that memory, and takes turns submitting them. Linux splits this into two halves (**KMS** for setting modes and putting images on screen, **DRM** for everything else), and that split is worth copying.

Drivers for real Intel, AMD or NVIDIA GPUs are huge projects on their own, which is exactly why virtio-gpu comes first. The important part is that the compositor and the apps only ever see surfaces, damage and fences. Whether those end up in a framebuffer, in virtio-gpu or in a real GPU is the driver's business.

### Video and Codecs

Playing a video sounds like it needs a lot from the kernel. It needs surprisingly little, though, because most of the work is plain computation.

Video is huge without compression. One 1080p frame, in the format video usually uses (YUV 4:2:0, about 1.5 bytes per pixel), is about 3.1 MB. At 30 frames a second, that is around 93 MB every second. A typical H.264 stream for the same video is about 5 megabits a second, roughly 150 times smaller. A **codec** is the code that turns one into the other: an encoder compresses, and a decoder turns the compressed stream back into frames.

Decoding is just math. It reads bytes, does a lot of integer and SIMD arithmetic, and writes pixels. It needs no hardware and no system calls in its inner loops, so a decoder is a library that runs entirely in ring 3, the same way the math library did in the last chapter.

GatOS already handles the hard part of that. The lazy FPU code from Chapter 14 saves state with `xsave` whenever the CPU supports it, so a decoder using AVX registers in ring 3 keeps them across context switches.

Once a frame is decoded, it still has to become something the screen understands. Video frames are in YUV (one brightness value per pixel, with the color stored at a quarter of the resolution), while the screen wants RGB. Converting means a few multiplications per pixel, about 2 million times per 1080p frame.

SIMD makes that cheap on a CPU. A GPU can make it free, since most GPUs can show a YUV image directly, as an **overlay plane** on top of everything else.

The rest is timing. Every compressed frame carries a **presentation timestamp**, the moment it should appear on screen. A player decodes a few frames ahead into a small queue of surfaces, and shows each one when `SYS_TIME_NS` reaches its timestamp. If decoding falls behind, it skips frames instead of drifting.

With sound (which needs an audio driver first, and Intel HD Audio is one more PCI device with rings in memory), the audio clock becomes the one everything else follows, since people notice a skip in sound much more than a dropped frame.

Many GPUs also have dedicated video engines that decode H.264 or H.265 in hardware. Using one is a GPU driver feature, like any other command. A player would try the hardware path first and fall back to the software decoder.

For Pawstack, this means codecs never go into the kernel at all. The kernel provides memory, time, surfaces and (later) audio. A decoder is a library, written in Gata or ported from C the way fdlibm was. And because the window, the surface and the timing all come from the same building blocks, a video player is just one more window to the compositor.

## Ambitions

Next to the rebuild and the pillars, there are the things that simply never end, the kind of work from "What Grows Without a Chapter".

More real hardware is the first. Almost everything in this book was tested on QEMU, and every real machine I booted GatOS on found something QEMU never did. The xHCI chapter alone is proof. Every new laptop is a new bug report.

The `_S5_` scan from the last chapter should eventually become a real AML interpreter, which would bring proper power management with it, like sleep, battery status and fan control on laptops. And Gata itself will keep growing, with every new libgata module adding one more thing a Gata programmer never has to think about.

None of these change the architecture. That is the point. GatOS 3.0 is where the skeleton gets rebuilt to be strong. Everything after it is GatOS getting better at being itself.

## Author's Ending Note

When I started GatOS, I had never written a line of kernel code. I did not know what a page table was, or why anyone would need more than one kind of interrupt controller. I learned most of it the hard way, usually at 3 in the morning, staring at a QEMU window that had just rebooted itself for the hundredth time.

This book started as notes to myself, mainly so I would not forget how things worked. Somewhere along the way, it turned into something I hoped other people could use, which is the guide I wish I had when I started. Resources for this kind of work are scattered, often outdated and rarely written for beginners. If these chapters made even one part of it less scary for you, then they did their job.

GatOS is not finished. It never really will be. That is part of the fun. There is always one more driver, one more bug, one more thing that works on QEMU and not on real hardware. But the core is here, it boots, it runs programs, and it spins a donut. That is more than I thought I would ever build when I wrote the first line of Chapter 1.

Thank you for reading along, all the way to the end. If something did not make sense, or you found a bug (you probably did), or you built something on top of GatOS, I would love to hear about it. As I said in the very first chapter, "I don't bite".

This is all for now. Go out with your friends, life isn't all about computers. Real people is what makes all of this worth it. 

As for me, well, you'll see me hanging around. If I ever get some time, maybe we'll meet again in GatOS 3.0. Who knows?

Dream on, kiddo.

~ Chatzikallias Panagiotis (aka, ApparentlyPlus)

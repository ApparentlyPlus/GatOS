# Chapter 10: ACPI, the APIC and Timers

Welcome to acronym land! ACPI, RSDP, MADT, LAPIC, I/O APIC, PIT, HPET, TSC... By the end of this chapter, you will know what every single one of them means, and why one PC needs so many of them.

Right now, there is no way to write `sleep_ms(100)` in GatOS. There is no clock to count those 100 milliseconds, and even if there was, nothing could interrupt the kernel to say they are up. Since Chapter 6, the old PIC has been masked off and interrupts have been disabled. A scheduler would have nothing to wake it up either.

Chapter 6 also left two loose ends behind. It called `disable_pic()` without explaining a single line of it, then sent an EOI after every hardware interrupt with nothing more than "we will explain the significance of EOIs in the APIC chapter".

This is the APIC chapter. It takes three steps, and each one needs the one before it:

1. **ACPI**, to find the hardware. Modern interrupt controllers and timers do not live at fixed addresses. To learn where everything is, we have to read the tables the firmware left behind.
2. **The APIC**, to route interrupts. One controller sits inside every CPU core and another sits out by the devices, with a firmware table telling us how the wires between them are actually connected.
3. **Timers**, to keep time. The PC has four different clocks, none of them perfect. We will play them against each other until we can trust the best ones.

All three are called from `kernel_bootstrap()`, right after the heap:

```c
acpi_init(mb);
apic_init();
timer_init();
```

## Why We Need a Map

Think back to Chapter 4, when we set up the serial port. We wrote to port `0x3F8` and that was it. We never had to look that address up anywhere, because COM1 has lived at `0x3F8` since the original IBM PC in 1981. The PIC is the same story at `0x20` and `0xA0`, and so is the old timer chip at `0x40` that we will meet later in this chapter. Those addresses are burned into every PC ever made.

That approach worked for a handful of devices from the 80s, but it does not scale. The interrupt controllers in this chapter are memory-mapped, and where they sit in physical memory is entirely up to the motherboard.

A server might have three I/O interrupt controllers where a laptop has one, and a timer chip might be there, or it might not. The kernel cannot guess any of this, and probing random physical addresses to see what answers is a great way to hang the machine.

The firmware, however, knows all of it, because it is the one that set the machine up in the first place. So the PC industry agreed on a standard format for the firmware to write that knowledge down and leave it in memory for the operating system: **ACPI**, the Advanced Configuration and Power Interface.

## What is ACPI, really?

ACPI is a standard for how firmware describes a machine to the operating system. Most of what we care about is a set of **tables** in memory, each one describing one part of the machine: the interrupt controllers, the timers, the power management registers, and so on.

ACPI is much bigger than tables, though. It also defines a whole bytecode language, AML, that the firmware uses to describe things like "how to turn this machine off" or "what to do when the lid closes". Running AML requires an interpreter, which is a serious project of its own. GatOS does not have one, and for everything in this chapter, the plain tables are enough.

The tables form a small tree:

```
RSDP  "where to start"
 └── RSDT or XSDT  "the list of every other table"
      ├── APIC  (the MADT, interrupt controllers)
      ├── HPET  (a timer)
      ├── FACP  (the FADT, power management)
      └── ...
```

The plan is simple. We find the root, follow it to the list, and read the tables we care about from there. Let's break it down piece by piece.

## Finding the RSDP

The root of the tree is the **RSDP**, the Root System Description Pointer. On old BIOS machines, finding it took some searching: the kernel had to scan a couple of memory ranges below 1 MiB, 16 bytes at a time, looking for the 8 byte signature `"RSD PTR "` (yes, with the trailing space). On UEFI machines, the firmware hands it over directly.

We get to skip both. GRUB is nice enough to include a copy of the RSDP in the Multiboot2 information we already parse. `multiboot_acpi_rsdp` simply looks for that tag, preferring the newer kind if both are present:

```c
multiboot_acpi_t* multiboot_acpi_rsdp(multiboot_parser_t* parser) {
    multiboot_tag_t* tag = find_tag(parser, MULTIBOOT_TAG_TYPE_ACPI_NEW);
    if (!tag) {
        tag = find_tag(parser, MULTIBOOT_TAG_TYPE_ACPI_OLD);
    }
    return (multiboot_acpi_t*)tag;
}
```

There are two kinds of tag because there are two versions of the RSDP. Here they are, from [`acpi.h`](/src/kernel/sys/acpi.h):

```c
/* RSDP 1.0 */
typedef struct {
    char Signature[8];
    uint8_t Checksum;
    char OEMID[6];
    uint8_t Revision;
    uint32_t RsdtAddress;
} __attribute__ ((packed)) RSDPDescriptor;

/* RSDP 2.0+ */
typedef struct {
    char Signature[8];
    uint8_t Checksum;
    char OEMID[6];
    uint8_t Revision;
    uint32_t RsdtAddress;
    uint32_t Length;
    uint64_t XsdtAddress;
    uint8_t ExtendedChecksum;
    uint8_t Reserved[3];
} __attribute__ ((packed)) RSDP2Descriptor;
```

Version 2 is just version 1 with a few more fields glued onto the end. ACPI grows everything this way, keeping the first 20 bytes fixed so that old software can still read the parts it understands.

`Signature` is the `"RSD PTR "` string from before. `OEMID` names whoever made the firmware (the boot banner's "manufacturer" comes from here). `Revision` tells us which version we are holding, where `0` means ACPI 1.0 and `2` or higher means the longer struct. `RsdtAddress` is the physical address of the table list (we will get to the two checksum fields in a moment).

The interesting newcomer is `XsdtAddress`, a 64-bit pointer to a *second* table list. Why ACPI needed a second one will make sense once we look at the lists themselves.

`acpi_find_rsdp` takes the tag and turns either version into the longer struct. This way, the rest of the code only ever deals with one shape:

```c
if (acpi_tag->type == MULTIBOOT_TAG_TYPE_ACPI_NEW) {
    RSDP2Descriptor* rsdp2 = (RSDP2Descriptor*)acpi_tag->rsdp;
    return acpi_validate_rsdp(rsdp2) ? rsdp2 : NULL;
} else if (acpi_tag->type == MULTIBOOT_TAG_TYPE_ACPI_OLD) {
    RSDPDescriptor* rsdp1 = (RSDPDescriptor*)acpi_tag->rsdp;
    static RSDP2Descriptor rsdp2;

    kmemcpy(rsdp2.Signature, rsdp1->Signature, 8);
    rsdp2.Checksum = rsdp1->Checksum;
    kmemcpy(rsdp2.OEMID, rsdp1->OEMID, 6);
    rsdp2.Revision = rsdp1->Revision;
    rsdp2.RsdtAddress = rsdp1->RsdtAddress;
    rsdp2.Length = sizeof(RSDP2Descriptor);
    rsdp2.XsdtAddress = 0;
    // ...
    return acpi_validate_rsdp((RSDP2Descriptor*)rsdp1) ? &rsdp2 : NULL;
}
```

A version 2 RSDP is returned as is, while a version 1 RSDP is copied field by field into a version 2 struct, with `XsdtAddress` set to `0` to mean "there is no XSDT". That struct is `static` because we hand out a pointer to it (a local variable would be gone the moment this function returns). The *original* is what gets validated, never the copy, since the copy's checksum would not match anything.

### Checksums

ACPI structures all carry a checksum. The rule behind it is simple: **add up every byte of the structure, and the total must be 0** (in 8 bits, wrapping around at 256).

The firmware makes this true by choosing the right value for the checksum byte. Let's say a tiny 4 byte "table" holds `0x10`, `0x20` and `0x30`, plus one checksum byte. The first three add up to `0x60`, and the firmware therefore sets the checksum to `0x100 - 0x60 = 0xA0`. Now the total is `0x100`, or `0x00` once it wraps around in 8 bits.

If any single bit anywhere in the table changes, the sum is off by that bit's value and no longer comes out to `0`. It is a weak check, since two errors can cancel each other out, but it reliably catches the usual suspects: a wrong pointer that lands on random memory, or a table that something scribbled over.

GatOS has one helper for it in [`acpi.c`](/src/kernel/sys/acpi.c):

```c
bool acpi_checksum_ok(const void* table, size_t length) {
    uint8_t sum = 0;
    for (size_t i = 0; i < length; i++)
        sum += ((const uint8_t*)table)[i];
    return sum == 0;
}
```

Because `sum` is a `uint8_t`, the wrap-around at 256 comes for free. We never have to take a modulo ourselves.

The RSDP is the odd one out, because it has *two* checksums:

```c
bool acpi_validate_rsdp(RSDP2Descriptor* rsdp) {
    if (!rsdp) return false;

    // The first 20 bytes have their own checksum, and 2.0 adds one over the whole structure
    if (!acpi_checksum_ok(rsdp, sizeof(RSDPDescriptor))) return false;
    return rsdp->Revision < 2 || acpi_checksum_ok(rsdp, rsdp->Length);
}
```

`Checksum` covers only the original 20 bytes, so that ACPI 1.0 software can still validate a 2.0 RSDP without knowing the newer fields exist. `ExtendedChecksum` covers the whole structure. We only check it when the revision says there is one.

>[!NOTE]
>Until this chapter, the RSDP was the *only* ACPI structure GatOS checksummed. The root table and every table found through it were trusted blindly. A broken MADT is worse than a missing one, because a missing one at least fails loudly.
>
>The fix is two more calls to the same helper: `acpi_init` panics if the root table does not add up, and `acpi_find_table` skips any table that does not, as if it was never there.

## The Table Header

All the tables past the RSDP start with the same 36 byte header:

```c
typedef struct {
    char Signature[4];
    uint32_t Length;
    uint8_t Revision;
    uint8_t Checksum;
    char OEMID[6];
    char OEMTableID[8];
    uint32_t OEMRevision;
    uint32_t CreatorID;
    uint32_t CreatorRevision;
} __attribute__ ((packed)) ACPISDTHeader;
```

Only three of these fields matter to us. `Signature` is four characters saying what the table is, like `"APIC"`, `"HPET"` or `"FACP"`. `Length` is the size of the whole table in bytes, header included. `Checksum` is the byte that makes everything add up to `0`, as above.

This uniform header is what makes the tree walkable at all, since we can look at any table without knowing what kind it is and still learn its name and its size.

### The RSDT and the XSDT

The RSDP points at the list of every other table. That list also comes in two flavors:

```c
typedef struct {
    ACPISDTHeader sdt_header; // signature "RSDT"
    uint32_t sdt_addresses[];
} __attribute__ ((packed)) RSDT;

typedef struct {
    ACPISDTHeader sdt_header; // signature "XSDT"
    uint64_t sdt_addresses[];
} __attribute__ ((packed)) XSDT;
```

Both are the standard header followed by an array of physical addresses, one per table, differing only in how wide those addresses are. The **RSDT** uses 32-bit addresses, which means every table has to live below 4 GiB. Back in 1996, nobody minded.

The **XSDT** arrived with ACPI 2.0 and uses 64-bit addresses, letting tables live anywhere in physical memory. It is the second list the RSDP's `XsdtAddress` points at (and the reason version 2 of the RSDP had to exist in the first place).

`acpi_init` prefers the XSDT whenever the firmware provides one:

```c
if (rsdp->Revision >= 2 && rsdp->XsdtAddress != 0) {
    xsdt_ok = true;
    rsdt_phys = rsdp->XsdtAddress;
} else {
    xsdt_ok = false;
    rsdt_phys = (uint64_t)rsdp->RsdtAddress;
}
```

You might have noticed that neither struct has a "number of entries" field. We do not need one, because the count falls out of `Length` once we take the header off and divide what is left by the size of one entry:

```c
entries_count = (root_header->Length - sizeof(ACPISDTHeader)) / sizeof(uint32_t); // RSDT
entries_count = (root_header->Length - sizeof(ACPISDTHeader)) / sizeof(uint64_t); // XSDT
```

An RSDT with a `Length` of 52, for example, holds `(52 - 36) / 4 = 4` tables.

>[!NOTE]
>The `sdt_addresses[]` member is a C feature called a *flexible array member*: an array with no size, at the very end of a struct. It takes up no space in `sizeof`, and indexing it simply reads the memory right after the header.

A flexible array member is a perfect fit for these tables. Each one is a fixed header followed by however many entries `Length` says.

## Reaching a Table

The RSDP hands us *physical* addresses, which the CPU cannot dereference. The PMM had the very same problem back in Chapter 7, and most of the time the answer is the same too:

```c
void* acpi_map_phys(uint64_t phys_addr, size_t size) {
    if (phys_addr == 0) return NULL;
    if (phys_addr + size <= kmem->physmap_end) return (void*)PHYSMAP_P2V(phys_addr);

    uint64_t page_offset = phys_addr & (PAGE_SIZE - 1);
    void* virt_addr = NULL;
    vmm_status_t status = vmm_alloc(NULL, align_up(size + page_offset, PAGE_SIZE), VM_FLAG_FOREIGN,
                                    (void*)(phys_addr - page_offset), &virt_addr);
    if (status != VMM_OK) {
        LOGF("[ACPI ERROR] Failed to map physical address 0x%lx (Status: %d)\n", phys_addr, status);
        return NULL;
    }

    return (void*)((uintptr_t)virt_addr + page_offset);
}
```

ACPI tables are firmware data sitting in RAM, usually near the very top of it. If the whole table falls inside the physmap, it already has a virtual address and there is nothing for us to do but return `PHYSMAP_P2V(phys_addr)`. On QEMU, this is always the case, as the boot log shows:

```
[ACPI] Root SDT mapped at 0xFFFF800007FE236A (Phys: 0x7fe236a)
```

That virtual address is just `PHYSMAP_VIRTUAL_BASE + 0x7fe236a`.

Some machines put their tables above the end of usable RAM, though, and for those we need the VMM. This is the `ACPI tables above RAM` row in the VMM's "who asks for what" table: `VM_FLAG_FOREIGN` and nothing else. The mapping is read-only and cacheable, and because the memory is foreign, the VMM will never hand those pages to the PMM when we unmap them. They were never the PMM's to begin with.

The page offset math is worth slowing down for. Since the VMM only maps whole pages and tables do not start on page boundaries, we map the page the table *starts* in, and add the offset back on top. Let's trace a 512 byte (`0x200`) table at physical `0x100000F80`:

1. `page_offset = 0x100000F80 & 0xFFF = 0xF80`. The table starts `0xF80` bytes into its page.
2. We map from `0x100000F80 - 0xF80 = 0x100000000`, the start of that page.
3. The size is `align_up(0x200 + 0xF80, 0x1000) = align_up(0x1180, 0x1000) = 0x2000`, which is two pages.
4. We return the start of the mapping plus `0xF80`. The table begins there.

>[!TIP]
>Why `size + page_offset`, and not just `size`? Try it with just `size`. `align_up(0x200, 0x1000)` is a single page, but the table starts `0xF80` bytes into that page. Only its first `0x80` bytes fit. The remaining `0x180` bytes spill over into the next page (which we never mapped), and the first read past byte `0x80` page faults. Adding the offset accounts for the part of the first page that comes *before* the table.

`acpi_unmap_phys` is the reverse. It has to know which kind of address it was given:

```c
void acpi_unmap_phys(void* virt) {
    uintptr_t v = (uintptr_t)virt;
    if (!v || (v >= PHYSMAP_VIRTUAL_BASE && v < PHYSMAP_P2V(kmem->physmap_end))) return;
    vmm_free(NULL, (void*)align_down(v, PAGE_SIZE));
}
```

A physmap address was never mapped by us, leaving nothing to undo. Anything else came from `vmm_alloc`, and goes back through `vmm_free` from the start of its page.

There is a small chicken-and-egg problem in mapping a table. To map it, we need its size. Its size lives in its header. And to read the header, the table has to be mapped.

The way out is to map it twice. We first map just the header, which is always 36 bytes, and read `Length` from it, before unmapping it and mapping the whole table:

```c
ACPISDTHeader* header = (ACPISDTHeader*)acpi_map_phys(rsdt_phys, sizeof(ACPISDTHeader));
// ...
uint32_t total_length = header->Length;
acpi_unmap_phys(header);

rsdt_virt = acpi_map_phys(rsdt_phys, total_length);
// ...
if (!acpi_checksum_ok(rsdt_virt, total_length)) {
    panic("Root SDT checksum mismatch.");
}
```

And that is all `acpi_init` does. It finds and validates the RSDP, picks the RSDT or the XSDT, maps it, and checks its checksum. The root table then stays mapped for good in `rsdt_virt`, since every table lookup from now on starts there.

### Finding a Table by Name

`acpi_find_table` walks the root table's entries, peeks at each table's header, and returns the first one whose signature matches:

```c
for (size_t i = 0; i < entries_count; i++) {
    uint64_t table_phys = 0;

    if (xsdt_ok) {
        table_phys = ((XSDT*)rsdt_virt)->sdt_addresses[i];
    } else {
        table_phys = ((RSDT*)rsdt_virt)->sdt_addresses[i];
    }

    ACPISDTHeader* header_virt = (ACPISDTHeader*)acpi_map_phys(table_phys, sizeof(ACPISDTHeader));
    if (!header_virt) continue;

    bool match = (kstrncmp(header_virt->Signature, signature, 4) == 0);
    uint32_t length = header_virt->Length;
    acpi_unmap_phys(header_virt);

    if (match) {
        void* table = acpi_map_phys(table_phys, length);
        if (table && !acpi_checksum_ok(table, length)) {
            LOGF("[ACPI] %.4s checksum mismatch, ignoring it\n", signature);
            acpi_unmap_phys(table);
            continue;
        }
        return table;
    }
}
```

Each candidate gets the same two-step treatment as the root table: we map its header, compare four characters, and unmap it again. Only the match gets mapped in full, checksummed, and returned, after which the caller owns that mapping and should give it back with `acpi_unmap_phys` once it is done.

Pay attention to the `kstrncmp` with a length of 4. Signatures are *not* null terminated. `"APIC"` is followed directly by the `Length` field. A plain `kstrcmp` would keep reading into it.

>[!NOTE]
>Watch out for the names, they are a classic ACPI trap. The table everyone calls the **MADT** has the signature `"APIC"`, while the one everyone calls the **FADT** has the signature `"FACP"`. GatOS uses the FADT for shutting the machine down and rebooting, in `power.c`. We will get to it in a later chapter.

We can now ask the firmware about anything it wrote down. Interrupts are first.

## Revisiting `disable_pic`

When we first met the PIC, it was legacy hardware that GatOS turns off, and `disable_pic()` got a one-liner saying it "uses functions we have explained" (it does not, really). Look at it again, though, because it does something odd for a function whose job is to *disable* a chip:

```c
void disable_pic(void) {
    // reinit the PIC to a known state before masking
    outb(PIC_COMMAND_MASTER, ICW_1);
    io_wait();
    outb(PIC_COMMAND_SLAVE, ICW_1);
    io_wait();

    // remap IRQs above the exception range (0-31)
    outb(PIC_DATA_MASTER, ICW_2_M);
    io_wait();
    outb(PIC_DATA_SLAVE, ICW_2_S);
    io_wait();

    outb(PIC_DATA_MASTER, ICW_3_M);
    io_wait();
    outb(PIC_DATA_SLAVE, ICW_3_S);
    io_wait();

    outb(PIC_DATA_MASTER, ICW_4);
    io_wait();
    outb(PIC_DATA_SLAVE, ICW_4);
    io_wait();

    outb(PIC_DATA_MASTER, 0xFF);
    outb(PIC_DATA_SLAVE, 0xFF);
}
```

Only the last two lines actually disable anything. Everything above them is a full *setup* of the chip. To understand why we bother configuring a PIC we are about to switch off, we need to know a bit more about how it works.

The PC has two 8259 PICs, a **master** and a **slave**, with 8 interrupt lines each. The slave's output is plugged into the master's line 2, which means the CPU only ever talks to the master. Setting them up is a fixed sequence of four "Initialization Command Words" (ICWs), sent to each chip in order:

* **ICW1** (`0x11`, sent to the command port) means "start initializing, and expect ICW4 at the end".
* **ICW2** (sent to the data port) sets which *vector* this chip's line 0 becomes. GatOS picks `0x20` (32) for the master and `0x28` (40) for the slave.
* **ICW3** describes how the two chips are wired together. The master gets a bitmask of which of its lines has a slave on it, `0x04` (bit 2). The slave gets its own line number on the master, `2`.
* **ICW4** (`0x01`) selects "8086 mode", the only mode anyone has used in decades.

ICW2 is the one that matters. When the BIOS hands over control, the master PIC's lines 0 to 7 are mapped to vectors 8 to 15. That was perfectly fine for the original 8086, but Intel later claimed vectors 0 to 31 for CPU exceptions. With the BIOS settings, line 0, the timer, raises vector 8, and vector 8 is the **double fault**. Every single timer tick would look like the CPU crashing.

Oh no!

Masking is the real off switch. Remapping first is insurance, since the PIC is a chip from 1976 sitting behind firmware we did not write.

If anything ever does slip out of it (a *spurious* interrupt, say, which we will meet shortly), we want it to land on vector 39, safely out of the exception range, where the CPU will not mistake it for a crash. So we move the PIC out of harm's way first, and only then switch it off.

`io_wait` is a write to port `0x80`, an unused port, existing purely to waste a tiny bit of time. On real old hardware, the 8259 needed a moment to settle between commands.

### Why the PIC Had to Go

The PIC has plenty of limitations, but the most fundamental one is that there is exactly one of it for the whole machine: two chips, 15 usable lines, wired to one CPU. Imagine a machine with 16 cores. Which core should get the keyboard interrupt? The PIC's answer is always "the one I'm wired to". There is also no way at all for one core to interrupt another, something every multicore kernel needs.

Intel's answer was the **APIC**, the Advanced Programmable Interrupt Controller, whose key idea is to split the job in two:

```
 keyboard   timer chip   disk  ...
     │          │          │
     ▼          ▼          ▼
 ┌────────────────────────────┐
 │          I/O APIC          │  routes each device's line to a CPU
 └─────────────┬──────────────┘
               │  interrupt messages
      ┌────────┴─────────┐
      ▼                  ▼
 ┌──────────┐      ┌──────────┐
 │  LAPIC   │      │  LAPIC   │  one per core, decides when the core gets it
 │  core 0  │      │  core 1  │
 └──────────┘      └──────────┘
```

The **I/O APIC** sits out by the devices. Every device's interrupt line ends up on one of its pins, and for every pin, it keeps an entry saying which vector to raise, on which core.

The **Local APIC** (LAPIC) sits inside every CPU core. It receives the I/O APIC's messages, decides when its core is ready to take one, and has a few interrupt sources of its own, including a timer we will lean on heavily later on.

GatOS runs on a single core, so only one LAPIC matters to us. The design is the same either way, though. We are about to set up both halves.

## The Local APIC

`lapic_init` in [`apic.c`](/src/kernel/sys/apic.c) starts by making sure there is a LAPIC at all:

```c
uint32_t a, b, c, d;
cpuid(1, 0, &a, &b, &c, &d);
if (!(d & (1 << 9))) {
    panic("System does not support APIC!");
}
```

This is CPUID leaf 1, `EDX` bit 9 (the same leaf `cpu_init` reads its features from), and since every x86-64 CPU has a LAPIC, it is mostly a sanity check.

The LAPIC is configured through **memory-mapped registers**. Just like the framebuffer, it is a range of physical addresses that does not lead to RAM at all. Reads and writes to that 4 KiB page go straight to the LAPIC.

Its location is stored in an MSR, `IA32_APIC_BASE` (`0x1B`), where bits 12 to 51 hold the physical address of the register page and bit 11 says whether the LAPIC is enabled (bit 8, while we are at it, marks the bootstrap processor, the core that started first). We read the MSR, make sure the enable bit is set, and pull the address out of it:

```c
uint64_t apic_msr = read_msr(MSR_IA32_APIC_BASE);
if (!(apic_msr & MSR_APIC_BASE_ENABLE)) {
    LOGF("[APIC] LAPIC hardware disabled in MSR. Enabling...\n");
    apic_msr |= MSR_APIC_BASE_ENABLE;
    write_msr(MSR_IA32_APIC_BASE, apic_msr);
}

uint64_t phys_base = apic_msr & MSR_APIC_BASE_ADDR;
```

`MSR_APIC_BASE_ADDR` is `0x000FFFFFFFFFF000`, keeping bits 12 to 51. On practically every machine the base is `0xFEE00000`, but nothing forces the firmware to leave it there.

>[!NOTE]
>This mask used to be `0xFFFFF000`, which quietly throws away everything above bit 31. On a machine that moved its LAPIC above 4 GiB, GatOS would have mapped the wrong page and talked to whatever happened to live at the truncated address. Since the LAPIC sits at `0xFEE00000` on everything I have ever seen, QEMU included, it never mattered. It is one of those bugs you only find by asking "why that number?" while writing it down.

We then map the page using the device flags from the VMM's table:

```c
if (vmm_alloc(NULL, PAGE_SIZE, VM_FLAG_WRITE | VM_FLAG_FOREIGN | VM_FLAG_DEVICE, (void*)phys_base, &virt_addr) != VMM_OK)
    panic("Failed to map LAPIC memory.");
lapic_base = (uint64_t)virt_addr;
```

This is what `VM_FLAG_DEVICE` was made for. It makes the page **uncacheable**, and for device registers that is mandatory. Consider the LAPIC timer's "current count" register. It counts down all on its own. With caching, our first read would fetch it into the CPU's cache, and every later read would get the same stale value straight back from the cache.

The register would be ticking away and we would never see it move. Writes are even worse. A cached write might sit in the cache for a while before it reaches the device, and to a device, *when* a write happens is often the whole point.

The LAPIC's registers are all 32 bits wide, each at a fixed offset into that page:

```c
void lapic_write(uint32_t reg, uint32_t value) {
    if (lapic_base == 0) return;
    *(volatile uint32_t*)(lapic_base + reg) = value;
}

uint32_t lapic_read(uint32_t reg) {
    if (lapic_base == 0) return 0;
    return *(volatile uint32_t*)(lapic_base + reg);
}
```

The uncacheable mapping takes care of the CPU. The `volatile` takes care of the *compiler*, for the same reason the spinlock's `locked` field is. Without it, GCC sees an ordinary memory access and assumes memory does not change behind its back. If we read the same register twice in a loop, it is allowed to read it once and reuse the value.

If we write the same register twice, it is allowed to drop the first write. `volatile` tells the compiler that every single access here has a side effect, and that it must do what we wrote, no more and no less. Keep this in mind, because it comes back as a bug once we get to the timers.

### Switching It On

The LAPIC is switched on through its spurious interrupt register:

```c
lapic_write(LAPIC_SPURIOUS, LAPIC_SW_ENABLE | LAPIC_SPURIOUS_IV);
lapic_write(LAPIC_TPR, 0);
```

The **Spurious Interrupt Vector Register** holds the LAPIC's real on switch, bit 8 (`LAPIC_SW_ENABLE`). The MSR's enable bit only says "this LAPIC exists", while bit 8 here says "and it is accepting interrupts". The same register also holds a vector number (`0xFF` in our case) for spurious interrupts.

Spurious interrupts are harmless noise, and the dispatcher ignores them. But where do they come from? Interrupt delivery is not instant. A device raises its line, the LAPIC signals the core, and the core begins the process of accepting the interrupt.

If the device drops its line in the middle of that, by the time the core asks "which vector is this?", there is no interrupt left to name. The LAPIC cannot take its signal back, so it answers with the spurious vector instead, its way of saying "sorry, false alarm".

The choice of `0xFF` is not arbitrary either. On some older CPUs, the bottom 4 bits of this vector are hardwired to `1`, and whatever you write, you get `xxxx1111` back. `0xFF` is the one choice that comes out the same everywhere.

That leaves the **Task Priority Register** (TPR), set to `0`. To explain what that means, we first need to look at how the LAPIC decides *when* to deliver an interrupt.

## Priorities, and Why We Send an EOI

This is the promise from Chapter 6. Why does the dispatcher have to send an **EOI** (End of Interrupt) after every hardware interrupt, and what happens if it does not?

The LAPIC groups the 256 vectors into 16 **priority classes**, using the top 4 bits of the vector. Vectors `0x20` to `0x2F` are class 2, vectors `0x30` to `0x3F` are class 3, and so on, all the way up to `0xF0` to `0xFF` in class 15. A higher class means a higher priority.

The LAPIC also keeps two 256-bit registers, with one bit per vector in each:

* **IRR** (Interrupt Request Register) marks vectors that have arrived and are waiting.
* **ISR** (In-Service Register) marks vectors that were delivered to the core and whose handlers have not finished yet.

When an interrupt arrives, its IRR bit gets set. The LAPIC delivers it once its class is higher than everything currently in service (and higher than the TPR). Delivery moves the bit from the IRR to the ISR, and from that point on, everything of the same class or lower has to wait.

Let's trace this with the scheduler's timer on vector 32 (class 2), and a disk interrupt on vector 35 (also class 2) that arrives while the timer handler is still running:

1. The timer fires. IRR bit 32 is set. Nothing is in service and class 2 is above the TPR of 0. It is delivered, and ISR bit 32 is set.
2. The disk interrupt arrives. IRR bit 35 is set. But ISR bit 32 is class 2, and 35 is also class 2, not higher. It waits.
3. The timer handler finishes, and the dispatcher writes `0` to the EOI register.
4. The EOI clears the highest set ISR bit, 32. Nothing is in service anymore.
5. The disk interrupt is delivered, and ISR bit 35 is set.

Now replay the same sequence without step 3. ISR bit 32 stays set *forever*. Every interrupt in class 2 or below is blocked for good, which covers the timer, the keyboard, and pretty much every device we will ever have. The system simply goes quiet, without a crash or an error message to tell you why.

This is why the dispatcher sends an EOI even for interrupts nobody registered a handler for. The LAPIC delivered *something*. That something has to be acknowledged.

The TPR is a floor on top of all this, meaning "don't deliver anything at or below this class". GatOS sets it to `0`, blocking nothing. A kernel could raise it temporarily to hold off unimportant interrupts while it does something urgent, without having to turn interrupts off entirely.

Here is a question worth sitting with. The dispatcher returns *early* for the spurious vector, without sending an EOI, while every other hardware vector gets one. Why the exception?

The answer is that a spurious interrupt never set an ISR bit in the first place, since it is the LAPIC saying "false alarm" rather than making a real delivery. Keep in mind that an EOI does not carry a vector number: it always clears the *highest* bit that is set in the ISR. An EOI for a spurious interrupt would therefore clear somebody else's bit.

If the spurious interrupt arrived while the timer handler was running, that EOI would mark the timer as finished while it is still running. A real interrupt could then barge in on top of it. That is why Intel's manual is very clear on this one: never send an EOI for a spurious interrupt.

## The Local Vector Table

Besides the interrupts that arrive from outside, the LAPIC has a few interrupt sources of its own that never go through the I/O APIC. Each of them gets a register in the **Local Vector Table** (LVT):

| Register | Source |
| --- | --- |
| `LAPIC_LVT_TIMER` (`0x320`) | The LAPIC's own timer (more on it later) |
| `LAPIC_LVT_THERMAL` (`0x330`) | The CPU is overheating |
| `LAPIC_LVT_PERF` (`0x340`) | A performance counter overflowed |
| `LAPIC_LVT_LINT0` (`0x350`) | Local interrupt pin 0 |
| `LAPIC_LVT_LINT1` (`0x360`) | Local interrupt pin 1 |
| `LAPIC_LVT_ERROR` (`0x370`) | The LAPIC itself detected an error |

The LVT entries all share roughly the same layout:

| Bits | Field |
| --- | --- |
| 0 to 7 | Vector |
| 8 to 10 | Delivery mode (`000` normal, `100` NMI, `111` ExtINT, ...) |
| 13 | Polarity, `1` means active low (LINT pins only) |
| 15 | Trigger mode, `1` means level (LINT pins only) |
| 16 | Mask |
| 17 to 18 | Timer mode (timer only) |

LINT0 and LINT1 are two physical pins on the CPU. What is wired to them depends on the motherboard, and as usual, the firmware tells us through ACPI. To read that, we need the most important table in this chapter.

## The MADT

The **MADT** (Multiple APIC Description Table, signature `"APIC"`) is ACPI's description of every interrupt controller in the machine. It begins with the usual header and two more fields:

```c
typedef struct {
    ACPISDTHeader header;
    uint32_t local_apic_address;
    uint32_t flags;
} __attribute__((packed)) MADTHeader;
```

After that comes a list of variable-length **records**, back to back until `Length` runs out, each starting with its type and its own length:

```c
typedef struct {
    uint8_t type;
    uint8_t length;
} __attribute__((packed)) MADTRecordHeader;
```

If this feels familiar, it should. It is the same idea as the Multiboot2 tags GRUB gives us. We do not need to understand a record in order to skip it: we read its `length`, jump ahead by that many bytes, and look at the next one.

```c
uint8_t* start = (uint8_t*)(madt + 1);
uint8_t* end = (uint8_t*)madt + madt->header.Length;

while (start < end) {
    MADTRecordHeader* header = (MADTRecordHeader*)start;
    // ... look at header->type ...
    start += header->length;
}
```

`madt + 1` is pointer arithmetic on a `MADTHeader*`, pointing right past the header at the first record. The record types GatOS cares about are:

| Type | Record | What it says |
| --- | --- | --- |
| 0 | Local APIC | "There's a core with this APIC ID" |
| 1 | I/O APIC | "There's an I/O APIC at this address, starting at this GSI" |
| 2 | Interrupt Source Override | "ISA IRQ `x` is actually wired to pin `y`" |
| 4 | Local APIC NMI | "This core's LINT pin `n` is wired to the NMI line" |
| 5 | Local APIC Address Override | "The LAPIC is at this 64-bit address" |

Type 5 is ACPI's own fix for the 32-bit problem we already saw with the RSDT, since `local_apic_address` in the header is only 32 bits wide. GatOS reads the base from the MSR instead (the MSR is always right) and ignores both.

### NMIs

`lapic_init` only cares about type 4. An **NMI** (Non-Maskable Interrupt) is vector 2, the one interrupt that `cli` cannot block. It is reserved for "drop everything" events, like hardware errors, memory parity failures, or a watchdog checking that the system has not hung. The firmware tells us which LINT pin the NMI line is wired to. Here, we program that pin's LVT entry to deliver an NMI:

```c
// NMI records name ACPI processor UIDs, not APIC IDs, so find ours in the LAPIC records first
uint32_t my_uid = 0xFFFFFFFF;
for (uint8_t* p = start; p < end; p += ((MADTRecordHeader*)p)->length) {
    MADT_LAPIC* rec = (MADT_LAPIC*)p;
    if (rec->header.type == MADT_TYPE_LAPIC && rec->apic_id == my_id) {
        my_uid = rec->acpi_processor_id;
        break;
    }
}

while (start < end) {
    MADTRecordHeader* header = (MADTRecordHeader*)start;
    if (header->type == MADT_TYPE_NMI) {
        MADT_NMI* nmi = (MADT_NMI*)header;
        // 0xFF targets all processors
        if (nmi->acpi_processor_id == 0xFF || nmi->acpi_processor_id == my_uid) {
            uint32_t lvt_reg = (nmi->lint == 0) ? LAPIC_LVT_LINT0 : LAPIC_LVT_LINT1;
            uint32_t lvt = LVT_DELIVERY_NMI;

            // Same polarity encoding as an ISO. NMIs are always edge triggered, so the
            // trigger bits don't matter
            if ((nmi->flags & 0x03) == 0x03) lvt |= LVT_ACTIVE_LOW;
            lapic_write(lvt_reg, lvt);
            LOGF("[APIC] Configured LINT%u as NMI\n", nmi->lint);
        }
    }
    start += header->length;
}
```

An NMI record can apply to a single core, or to all of them when its processor ID is `0xFF`. The first loop exists because of how a record names its core.

>[!IMPORTANT]
>A core has *two* different numbers, and they look identical. The **APIC ID** is the hardware's number for the core, the one the LAPIC's ID register gives you. The **ACPI processor UID** is the firmware's number for the same core. On small machines they are often the same, while on big ones they often are not. NMI records use the UID.

The old version of this loop compared the record's UID straight against the LAPIC's APIC ID, under a comment that even said "match by local APIC ID". On QEMU, the only NMI record says `0xFF` (all processors), so the comparison never ran and nothing broke. On a machine with per-core records and mismatched numbering, though, a core would have programmed some *other* core's NMI pin, or none at all.

The fix translates first, by finding the type 0 record whose APIC ID is ours and using the UID that record pairs it with. While I was in there, I noticed the record's polarity flags were being ignored as well (they use the same encoding as an Interrupt Source Override, which we will take apart shortly).

On QEMU, this prints:

```
[APIC] Configured LINT1 as NMI
```

LINT1 as NMI is the classic PC wiring. LINT0 traditionally receives the old PIC's output, as a fallback path called "virtual wire mode" that the firmware usually leaves set up. GatOS does not touch it, and does not have to: the PIC on the other end of that wire is masked, and nothing ever comes out of it. Because of it, `disable_pic` still matters with an APIC in the machine. The PIC is still plugged into LINT0.

>[!NOTE]
>Modern CPUs also support **x2APIC**, a newer LAPIC mode where the registers are MSRs instead of a memory page. `lapic_init` notices it and logs it, and then ignores it. In the words of the source: "we are NOT handling that lol, I got enough on my plate". The memory-mapped mode we use works on every x86-64 CPU, x2APIC ones included.


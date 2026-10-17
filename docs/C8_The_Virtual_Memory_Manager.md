# Chapter 8: The Virtual Memory Manager

Last chapter promised a boss fight, and here it is. Welcome! If you made it through the buddy allocator and the slab, you are more ready for this than you think. Grab a coffee, though. It's a long one.

So far, every allocator we have built deals in physical memory. The PMM hands out pages and merges buddies as it goes. The slab packs small objects into those pages, so a 40 byte struct no longer costs us 4 KiB. Both of them reach memory through the physmap.

The virtual address space, on the other hand, has not changed since Chapter 5. It still holds exactly two things, the kernel image at `KERNEL_VIRTUAL_BASE` and the physmap at `PHYSMAP_VIRTUAL_BASE`, and nothing has touched the page tables since. We can allocate physical memory all day long, but we cannot put a single new page anywhere in virtual memory.

This is the VMM's job, and it is, by a mile, the biggest file in the GatOS memory subsystem (the comment at the top of [`vmm.c`](/src/kernel/memory/vmm.c) literally says "This was hell to write :D"). We are going to build it up slowly: first the why, then the bookkeeping, then the page tables, and only at the very end the init code that turns it on.

## What's Wrong With the Physmap?

This is a fair question. We already have every byte of RAM mapped, and getting at any of it is as simple as taking a physical address from the PMM and turning it into a pointer with `PHYSMAP_P2V`. Why would we need yet another subsystem on top of that?

Because the physmap is a mirror, and a mirror can only show you what's already there, mapping physical address `X` to `PHYSMAP_VIRTUAL_BASE + X`, for every `X`, with the same flags, forever. Everything it can't do falls out of that one sentence:

* It can't control permissions, since every page in the physmap is writable and kernel-only. There's no way to say "this page is read-only" or "userspace may touch this page" without also saying it about every other page that happens to sit next to it. Of all the combinations of `PAGE_USER` and `PAGE_WRITABLE`, the physmap uses exactly one.
* It can't reach device registers. They live at physical addresses too (that's MMIO), but the physmap stops at the end of RAM, plus whatever stretch it took to cover the framebuffer. A timer chip at `0xFED00000` is simply not in there.
* It can't give a process a private view, even though we picked the higher half design back in Chapter 2 on the promise that every process gets its own lower half. The physmap lives in the higher half and looks the same to everyone, by design.
* It can't fake memory. Demand paging, which the same chapter also talked about, only gives a page real backing the first time someone touches it, and a mirror of RAM has no concept of "not there yet".

Each of those needs someone to write *new* page table entries at runtime, at addresses of our choosing, with flags of our choosing, and to remember what they wrote so they can take it back later. That someone is the VMM.

>[!NOTE]
> Textbooks will tell you the VMM's other big job is stitching scattered physical frames into one contiguous virtual range, so a 64 KiB buffer doesn't need 64 KiB of contiguous RAM. GatOS only does that for lazy memory (you'll see it near the end). For everything else, it asks the PMM for one contiguous block and maps that instead.
>
> It's simpler, it lets us use 2 MiB pages, and the buddy allocator from last chapter is good at keeping large blocks around. If fragmentation ever becomes a problem, this is the first thing I'll change.

## The Life of One Allocation

All of that is still pretty abstract. Before any code, let's follow one allocation from start to finish, and keep it as a map for the rest of the chapter.

Say a VMM manages the range `[0x400000, 0x410000)`, it has never handed anything out, and someone calls `vmm_alloc` for 4 bytes, writable.

1. The VMM rounds the size up to whole pages, because the page tables only deal in whole pages. 4 bytes become 4 KiB.
2. It looks for the lowest free spot in its range that fits 4 KiB. Nothing is taken, so that's `0x400000`.
3. It asks the PMM for a physical page. Let's say the PMM hands back `0x2A3000`.
4. Virtual `0x400000` has no page tables behind it at all, so the VMM walks down from the PML4. Whenever it hits an empty entry on the way, it fills it with a fresh page from the PMM, used as the next table down. Every table is reached through `PHYSMAP_P2V`, like everything else physical.
5. At the bottom, it writes one PT entry, `0x2A3000 | present | writable`.
6. Finally, it writes down "`[0x400000, 0x401000)` is taken, writable, and it's my own RAM" somewhere it can find it again.

From that point on, any access to virtual `0x400000` lands on physical `0x2A3000`. The caller never needs to know that number. Freeing it runs the same steps backwards. We look up the record, clear the mapping, give `0x2A3000` back to the PMM and forget the record.

Every step on that list is a section of this chapter. Step 6 is the bookkeeping, which is the hardest part to do fast, while step 2 is finding room, and steps 4 and 5 are the page table plumbing. The whole thing glued together is `vmm_alloc`.

>[!NOTE]
> The VMMs in Linux or Windows do a lot more than this. They evict pages to disk (swap) when RAM runs out, share one physical page between several address spaces until someone writes to it (copy-on-write), and map files straight into memory.
>
> GatOS does none of those yet. There's no disk driver to swap to, and copy-on-write only matters once processes can clone themselves. Both are on the list of future improvements at the bottom of [`vmm.h`](/src/kernel/memory/vmm.h).

## Address Spaces

The first thing to pin down is what a VMM *owns*. In GatOS, one VMM instance manages one address space. `vmm_t` describes exactly that:

```c
typedef struct {
    uint64_t pt_root;
    vm_object* objects;
    uintptr_t alloc_base;
    uintptr_t alloc_end;
} vmm_t;
```

`pt_root` is the physical address of this address space's PML4. Once it is loaded into `cr3`, the CPU sees the world through this VMM's page tables. We store the physical address because that is what `cr3` expects, and we can always reach the table through the physmap anyway.

`alloc_base` and `alloc_end` are the window this VMM is allowed to hand out. Anything outside `[alloc_base, alloc_end)` is none of its business. `objects` is the list of everything it has handed out so far (it gets its own section in a minute).

Remember the note from last chapter, that there's one PMM, one slab, but **many** VMMs? There's always exactly one *kernel* VMM, plus one more for every process. Pretty much every function in [`vmm.h`](/src/kernel/memory/vmm.h) takes a `vmm_t*` as its first argument, and passing `NULL` means "the kernel's". You'll see `vmm_alloc(NULL, ...)` all over the kernel.

The two kinds get very different windows:

| VMM | `alloc_base` | `alloc_end` |
| --- | --- | --- |
| Kernel | one page past `KEND` (in the higher half) | `0xFFFFFFFFFFFFF000` |
| Process | `0x400000` (4 MiB) | `0x00007FFFFFFFF000` |

The kernel one starts right after the kernel image, plus a one page gap so nothing the VMM hands out sits flush against the kernel's last bytes. On QEMU's default machine that's `0xffffffff801aa000`, which leaves about 2046 MiB until the top of the address space.

Why squeeze the kernel's dynamic memory into the last 2 GiB, when the higher half is 128 TiB wide? There's a very good reason, but it only makes sense once processes have their own page tables. Hold that thought until the end of the chapter.

The process window covers the whole lower half, minus the first 4 MiB. That gap is the NULL pointer guard. Since nothing is ever mapped near `0x0`, dereferencing a NULL pointer (or `NULL + 0x40`, for a struct field) page faults instead of quietly reading something.

## Remembering What We Mapped

This one took me embarrassingly long to appreciate. The page tables already record what is mapped where, so why would the VMM need its own records on top of them?

Try answering these from the page tables alone:

* When someone calls `vmm_free(addr)`, how long is the thing that starts at `addr`? Page tables have no idea where one allocation ends and the next one begins. Two neighboring 8 KiB allocations look exactly like one 16 KiB allocation.
* When we unmap a page, do we give its physical frame back to the PMM? That depends. If it's RAM we allocated, yes. If it's a device register, absolutely not, because the PMM has never heard of that address and would add it to a free list.
* A page fault hits an address with no page table entry. Is that a bug, or a page we promised to someone and haven't backed yet? A missing entry looks the same either way.

Every allocation therefore gets a record, the `vm_object`:

```c
struct vm_object{
    uintptr_t base;
    size_t length;
    size_t flags;
    vm_object* next;
};
```

A virtual range (`base`, `length`) plus a set of flags. Other kernels call these VMAs (virtual memory areas). You will catch that name in a few GatOS functions too, like `vma_insert`. It means the same thing there. `next` is for walking them in address order, more on that later.

The flags decide how the memory behaves:

| Flag | Meaning |
| --- | --- |
| `VM_FLAG_WRITE` | Writable. Without it the range is read-only. |
| `VM_FLAG_EXEC` | Code may run from it. Without it, the CPU refuses to execute from it (if it can, more on that soon). |
| `VM_FLAG_USER` | Ring 3 may touch it. |
| `VM_FLAG_FOREIGN` | The physical memory behind it isn't ours. Never give it back to the PMM. |
| `VM_FLAG_LAZY` | Don't back it yet. The first touch of each page brings that page in. |
| `VM_FLAG_DEVICE` | It's device registers. Don't cache it. |

These are deliberately *not* the hardware `PAGE_*` bits. A `vm_object` describes what the memory is for. Later on, a small function turns that into whatever bits the CPU wants. `FOREIGN` and `LAZY` don't even have a hardware equivalent. They only mean something to the VMM.

>[!IMPORTANT]
> Keep in mind the defaults here. A `vm_object` with flags `0` is read-only, not executable, kernel-only, owned and eagerly backed. You have to opt *in* to every permission. We did this on purpose, because forgetting a flag should give you a fault you can debug, never a security hole you can't see.

### Public and Private Halves

If you look at the actual code, you'll notice the VMM never allocates a `vm_object` directly. It allocates this:

```c
typedef struct vmo_ext {
    uint32_t magic;
    uint32_t red_zone_pre;
    vm_object public;
    uint32_t red_zone_post;
    avl_node_t vma_node;
} vmo_ext;
```

`vmm_t` gets the same treatment:

```c
typedef struct {
    uint32_t magic;
    vmm_t public;
    bool is_kernel;
    avl_tree_t vma_tree; // VMA tree, sorted by base address
    spinlock_t lock;
} vmm_ctx;
```

The `public` part is what the rest of the kernel gets a pointer to. Everything around it is private to `vmm.c`. If this looks familiar, it should. It's the same paranoia we gave the PMM's free headers and the slab's free objects.

`magic` (`0xACCE55ED` for objects, `0xC0FFEEEE` for VMMs) says "this really is one of ours", and the red zones (`0xDEADC0DE`) on either side of the public part catch anyone who writes past the end of the struct they were handed.

`vmm_get_instance` gets from the public pointer back to the private struct:

```c
static inline vmm_ctx* vmm_get_instance(vmm_t* vmm) {
    if (vmm) {
        // public is embedded inside vmm_ctx; recover the outer struct
        vmm_ctx* internal =
            (vmm_ctx*)((uint8_t*)vmm - offsetof(vmm_ctx, public));
        if (!vmm_validate(internal)) return NULL;
        return internal;
    }

    // NULL means kernel VMM
    if (!vmm_validate(kernel_vmm)) return NULL;
    return kernel_vmm;
}
```

`offsetof(vmm_ctx, public)` is how many bytes into `vmm_ctx` the `public` field starts. Our pointer points at `public`, so step back that many bytes and you're at the start of the `vmm_ctx`. Then check the magic, because a caller could hand us any pointer at all. Every public VMM function starts with this. It is also where the `NULL` means kernel rule lives.

Keep this trick in mind (pointer to a member, step back by its offset, get the container), because it shows up again in about two sections, as the backbone of the whole tracking structure.

Both structs come from the slab, by the way, from two caches called `vmo_ext` and `vmm_ctx`. The previous chapter warned about this dependency. Let's put numbers on it. A `vmo_ext` is 80 bytes. With the slab's 8 byte allocation header on top, each one takes an 88 byte slot, and after the 64 byte `slab_t` header, 45 of those fit in one page.

Without the slab, each object would need a page of its own, and every allocation in the kernel would burn an extra 4 KiB just to *remember* itself. With it, the same 45 objects share one page.

## Keeping Track of Objects

We now have a pile of `vm_object`s that need somewhere to live.

The right data structure depends on what we ask of that pile:

1. Which object starts at `addr`? `vmm_free(addr)` asks this.
2. Which object *contains* `addr`? The page fault handler asks this on every lazy page, and the syscall layer will ask it to check every buffer userspace hands the kernel.
3. Where is a free gap of `N` bytes? `vmm_alloc` asks this every time.
4. What are all the objects, in address order? Destroying an address space, debugging and integrity checks all need this.

>[!IMPORTANT]
> **Why not a bitmap, like the simplest PMM from last chapter?**
>
> One bit per virtual page, `1` for used. It works great for physical memory, because physical memory is small. A process's lower half is 128 TiB. That's `2^47 / 2^12 = 2^35` pages. At one bit each, we are looking at **4 GiB of bitmap**. Per process. On a machine with 128 MiB of RAM.
>
> A bitmap also wouldn't know where objects begin and end, or what flags they have. That is what we needed records for in the first place. So no.

The obvious answer is a linked list sorted by `base`. Number 4 comes free with it, but everything else is a linear scan. A process with a few hundred objects (heap arenas, thread stacks, a few mapped buffers) pays a few hundred pointer chases on every lazy page fault. That doesn't sound like much, but page faults sit right on the hot path of a running program, and "a few hundred" grows with every thread.

A binary search tree, then, sorted by `base`, with `O(log n)` lookups. That sounds like it solves the problem.

It doesn't quite, because of how `vmm_alloc` picks addresses: it takes the *lowest* gap that fits (we'll see the code soon). On a fresh address space, that means every new object lands right after the previous one. Insert `0x400000`, then `0x401000`, then `0x402000`, and so on, into a plain BST:

```
0x400000
    \
    0x401000
        \
        0x402000
            \
            0x403000
                \
                ...
```

Every insert goes right. What we built is essentially a linked list, and lookups are back to `O(n)`, because our allocation pattern happens to be close to the worst case for a plain BST.

What we want is a tree that refuses to get lopsided.

### The AVL Tree

An AVL tree (named after Adelson-Velsky and Landis, two Soviet mathematicians, 1962) is a binary search tree with one extra rule. For every node, the heights of its left and right subtrees differ by at most 1. Height is the number of nodes on the longest path down to a leaf, where a leaf has height 1 and an empty subtree counts as 0.

That rule is enough to keep the whole tree's height within about `1.44 * log2(n)`. A tree with a million nodes is at most 28 levels deep, so every lookup touches at most 28 nodes.

The rule gets enforced after every insert and remove. The tree walks from the changed spot back up to the root, recomputing heights, and wherever a node's two sides differ by 2, it *rotates* that spot back into shape. Let's see the rotation with our worst case. Insert `A = 0x400000`, `B = 0x401000`, `C = 0x402000`:

```
Before:                  After rot_left(A):

A  (left 0, right 2)          B
 \                           / \
  B                         A   C
   \
    C
```

`A`'s left side has height 0 and its right side has height 2. Too much. And since `B` also leans right, this is the simple case: one *left rotation* around `A`. `B` moves up and becomes the root, `A` drops down to be `B`'s left child, and `C` stays where it was. The order is untouched (`A < B < C` still reads left to right), but the height went from 3 to 2.

The real thing lives in [`klibc/avl.c`](/src/klibc/avl.c):

```c
static avl_node_t* rot_left(avl_tree_t* tree, avl_node_t* x) {
    avl_node_t* y = x->right;
    avl_node_t* T = y->left;
    relink(tree, x->parent, x, y);
    y->left = x; x->parent = y;
    x->right = T; if (T) T->parent = x;
    upd_height(x);
    upd_height(y);
    return y;
}
```

**What's happening here:**

* `x` is the node that's too right-heavy (`A` above), `y` is its right child (`B`).
* `T` is `y`'s left subtree. It's everything between `x` and `y` in sorted order, so after the rotation it has to hang off `x`'s right side. In our tiny example it's empty.
* `relink` points whatever used to point at `x` (its parent, or the tree root) at `y` instead.
* `y` adopts `x` as its left child, and `x` adopts `T`.
* Heights get recomputed bottom up, `x` first since it's now below `y`.

`rot_right` is the mirror image. There is also one less obvious case. If `A` is right-heavy but `B` leans *left* (insert `0x400000`, `0x402000`, then `0x401000`), one rotation would just move the lopsidedness to the other side. So we rotate `B` right first, which turns it into the simple case, then rotate `A` left. That's all `fix_up` does:

```c
static void fix_up(avl_tree_t* tree, avl_node_t* n) {
    while (n) {
        upd_height(n);
        int b = bal(n);
        if (b > 1) {
            if (bal(n->left) < 0)
                rot_left(tree, n->left);   /* LR case */
            n = rot_right(tree, n);
        } else if (b < -1) {
            if (bal(n->right) > 0)
                rot_right(tree, n->right); /* RL case */
            n = rot_left(tree, n);
        }
        n = n->parent;
    }
}
```

`bal(n)` is left height minus right height, so anything above `1` is too left-heavy and anything below `-1` is too right-heavy. We walk up, fix, and repeat until we fall off the root.

>[!NOTE]
> As with the buddy XOR trick in the last chapter, this is pure algorithms, and the internet has far better animations of AVL rotations than I could ever draw in ASCII. If the double rotation feels like magic, go watch one.

Removal is the same idea with a few more cases (a node with two children swaps places with its in-order successor first). All of it lives in `avl_remove`.

### Intrusive Trees

Look at how a node is defined:

```c
typedef struct avl_node {
    struct avl_node *left, *right, *parent;
    int height;
} avl_node_t;
```

There is no key and no data pointer in there, only links. So how does the tree know what it is sorting?

It doesn't, and that's the point. The node gets *embedded* inside the thing being sorted. If you look back at `vmo_ext`, there it is, `avl_node_t vma_node`, sitting right at the end. This is called an **intrusive** data structure. We used the same idea for the PMM's free headers, which live inside the free blocks themselves. The tree never allocates anything, and putting an object in the tree costs zero allocations, because the node was already part of the object.

The cost is that the tree hands you back `avl_node_t*` pointers when what you need is the `vmo_ext` around them. Remember that `offsetof` trick?

```c
#define AVL_ENTRY(ptr, type, member) \
    ((type*)((char*)(ptr) - offsetof(type, member)))
```

Exactly the same thing `vmm_get_instance` did, wrapped in a macro. `AVL_ENTRY(n, vmo_ext, vma_node)` takes a node pointer and gives back the `vmo_ext` it lives in. Linux calls this `container_of`, and once you've seen it you'll spot it absolutely everywhere in kernel code.

Since the tree doesn't know what it's sorting, it asks us, and the VMM gives it a comparator that compares two nodes by the `base` of the objects around them:

```c
static int vma_cmp(const avl_node_t* a, const avl_node_t* b) {
    uintptr_t ba = AVL_ENTRY(a, vmo_ext, vma_node)->public.base;
    uintptr_t bb = AVL_ENTRY(b, vmo_ext, vma_node)->public.base;
    if (ba < bb) return -1;
    if (ba > bb) return 1;
    return 0;
}
```

The whole AVL implementation is generic, which is why it lives in `klibc` and not in the VMM (the scheduler will reuse it later for something completely different, sleeping threads sorted by wake-up time).

### Floor and Ceil

Looking up the object that *starts* at an address is the classic tree search, `avl_find`. But question 2 from earlier is harder. Given an address somewhere in the middle of an object, which object is it?

Since the tree is sorted by `base`, the object containing `addr`, if there is one, must be the one with the largest `base` that's still `<= addr`. Anything with a bigger `base` starts after `addr`, and anything with a smaller one is further left than that one. That's called the **floor** of `addr`:

```c
avl_node_t* avl_floor(avl_tree_t* tree, avl_node_t* key) {
    avl_node_t* n = tree->root, *res = NULL;
    while (n) {
        int c = tree->cmp(key, n);
        if (c < 0) n = n->left;
        else if (c > 0) { res = n; n = n->right; }
        else return n;
    }
    return res;
}
```

It's a normal search that remembers the last node it passed that was smaller than the key. When the search falls off the tree, that's the floor. `avl_ceil` is the mirror, the smallest node `>=` the key.

`vma_find_containing` finds the object that contains an address using the floor:

```c
static vmo_ext* vma_find_containing(vmm_ctx* vmm, uintptr_t addr) {
    vmo_ext key = {0};
    key.public.base = addr;
    avl_node_t* n = avl_floor(&vmm->vma_tree, &key.vma_node);
    if (!n) return NULL;
    vmo_ext* obj = AVL_ENTRY(n, vmo_ext, vma_node);
    if (addr < obj->public.base + obj->public.length) return obj;
    return NULL;
}
```

Pay attention to `key`, because the comparator only knows how to compare nodes that live inside `vmo_ext`s. To search for a plain address, we build a fake `vmo_ext` on the stack with only `base` filled in, then search using its node.

Then the floor candidate either reaches past `addr` (hit) or ends before it (`addr` sits in a gap, miss).

### The Public List

There is one last piece, the one `vm_object.next` and `vmm_t.objects` are for. The rest of the kernel doesn't know the tree exists, it only sees the public structs. The VMM therefore keeps a plain sorted linked list running through them as well, for anyone who wants to walk the objects in order:

```c
static void vma_insert(vmm_ctx* vmm, vmo_ext* obj) {
    avl_insert(&vmm->vma_tree, &obj->vma_node);

    avl_node_t* nx = avl_next(&obj->vma_node);
    avl_node_t* pv = avl_prev(&obj->vma_node);

    obj->public.next = nx ? &AVL_ENTRY(nx, vmo_ext, vma_node)->public : NULL;

    if (pv)
        AVL_ENTRY(pv, vmo_ext, vma_node)->public.next = &obj->public;
    else
        vmm->public.objects = &obj->public;
}
```

The tree already knows each node's in-order neighbors (`avl_next`, `avl_prev`), so after inserting into the tree, we just splice the new object in between its two neighbors in the list. No previous neighbor means it's the new head, and `vma_remove` does the reverse. There are two structures, but the tree is the one in charge, while the list just follows along.

## Finding Room

With the tree in place, we can answer question 3: where does a new allocation go?

```c
static uintptr_t vma_find_gap(vmm_ctx* vmm, size_t length, size_t virt_align) {
    uintptr_t cand = align_up(vmm->public.alloc_base, virt_align);

    while (cand && cand + length > cand && cand + length <= vmm->public.alloc_end) {
        vmo_ext key = {0};
        key.public.base = cand;

        avl_node_t* fn = avl_floor(&vmm->vma_tree, &key.vma_node);
        if (fn) {
            vmo_ext* f = AVL_ENTRY(fn, vmo_ext, vma_node);
            uintptr_t fend = f->public.base + f->public.length;
            if (cand < fend) { cand = align_up(fend, virt_align); continue; }
        }

        avl_node_t* cn = avl_ceil(&vmm->vma_tree, &key.vma_node);
        if (!cn)
            break;

        vmo_ext* c = AVL_ENTRY(cn, vmo_ext, vma_node);
        if (cand + length <= c->public.base)
            break;

        cand = align_up(c->public.base + c->public.length, virt_align);
    }

    if (!cand || cand + length <= cand || cand + length > vmm->public.alloc_end)
        return 0;
    return cand;
}
```

The idea is a candidate address, `cand`, that starts at the bottom of the window and keeps hopping forward until it lands somewhere that fits. Two things can be wrong with a candidate:

* It's inside an object, because the floor of `cand` reaches past it. We hop to the end of that object.
* The next object starts too soon, because the ceil of `cand` begins before `cand + length`. We hop to the end of *that* one.

If neither is true, the gap fits. The weird looking `cand + length > cand` checks are overflow guards. Near the top of the address space, adding `length` can wrap around to a tiny number, which would sail right through `<= alloc_end`.

Let's trace it. A process VMM (window starts at `0x400000`) holds two objects:

```
A: [0x400000, 0x402000)   8 KiB
B: [0x405000, 0x406000)   4 KiB
```

We ask for `0x3000` bytes (12 KiB), page aligned.

1. `cand = 0x400000`. Floor is `A`, which ends at `0x402000`, past `cand`. We're inside `A`. Hop: `cand = 0x402000`.
2. `cand = 0x402000`. Floor is still `A`, but `A` ends exactly at `cand`, so we're not inside it. Ceil is `B` at `0x405000`. Does `0x402000 + 0x3000 = 0x405000` fit before it? Exactly. Done, `0x402000`.

The 12 KiB request slotted perfectly into the gap between `A` and `B`. Now ask for `0x4000` (16 KiB) instead:

1. Same as before, `cand = 0x402000`.
2. Ceil is `B`. `0x402000 + 0x4000 = 0x406000`, which runs into `B`. Hop past `B`: `cand = 0x406000`.
3. `cand = 0x406000`. Floor is `B`, ending exactly at `cand`, fine. Ceil? Nothing above. Done, `0x406000`.

It picks the lowest gap that fits, every time. With a plain BST, that pattern would have been a disaster.

>[!NOTE]
> Each hop is two `O(log n)` tree lookups, but the number of hops depends on how many objects are too close together for the request. A badly fragmented address space with thousands of tiny gaps would make this crawl. With 128 TiB of lower half per process, though, you'd have to work pretty hard to get there.

There's also `vmm_alloc_at`, for when the caller wants a *specific* address, and that one doesn't search at all, it just needs to know whether the requested range is free:

```c
static bool vma_overlaps(vmm_ctx* vmm, uintptr_t start, size_t length) {
    vmo_ext key = {0};
    key.public.base = start;

    avl_node_t* fn = avl_floor(&vmm->vma_tree, &key.vma_node);
    if (fn) {
        vmo_ext* f = AVL_ENTRY(fn, vmo_ext, vma_node);
        if (f->public.base + f->public.length > start) return true;
    }
    avl_node_t* cn = avl_ceil(&vmm->vma_tree, &key.vma_node);
    if (cn) {
        vmo_ext* c = AVL_ENTRY(cn, vmo_ext, vma_node);
        if (c->public.base < start + length) return true;
    }
    return false;
}
```

In practice, we ask the same two questions once. Does the object before us reach into our range? Does the object after us start inside it? Two lookups, done.

## Talking to the Page Tables

Everything so far has been bookkeeping, and nothing we have seen writes a single page table entry. Time to fix that.

Back in Chapter 5, `build_physmap` wrote page tables with hand-picked indices (`PD_INDEX(pa)`, `PDPT_INDEX(KERNEL_VIRTUAL_BASE)` and friends), because it knew exactly which tables existed and what they mapped. The VMM is in a much worse spot. It gets an arbitrary virtual address and has to figure out at runtime which tables exist and where the walk ends.

### Walking

First, two helpers that turn the four separate `*_INDEX` macros into one formula:

```c
// Levels as the walkers count them: 0 = PML4, 1 = PDPT, 2 = PD, 3 = PT
static inline size_t index_at(uintptr_t virt, int level) {
    return (virt >> (39 - 9 * level)) & PT_ENTRY_MASK;
}

// Bytes one entry covers at a level: 512 GiB, 1 GiB, 2 MiB, 4 KiB
static inline uint64_t span_at(int level) {
    return 1ULL << (39 - 9 * level);
}
```

This is the address breakdown `virt_breakdown.py` prints, done as arithmetic. The PML4 index starts at bit 39, and every level down starts 9 bits lower: 39, 30, 21, 12. Each index is 9 bits wide (`PT_ENTRY_MASK` is `0x1FF`, 511), and an entry at a level covers `2^(that starting bit)` bytes.

`walk` uses them to find the entry that maps an address:

```c
static uint64_t* walk(uint64_t pt_root, uintptr_t virt, int* level) {
    uint64_t* table = (uint64_t*)PHYSMAP_P2V(pt_root);

    for (int l = 0; ; l++) {
        uint64_t* e = &table[index_at(virt, l)];
        *level = l;
        if (!(*e & PAGE_PRESENT)) return NULL;
        if (l == 3 || (l == 2 && (*e & PAGE_HUGE))) return e;
        table = (uint64_t*)PHYSMAP_P2V(PT_ENTRY_ADDR(*e));
    }
}
```

**What's happening here:**

* Start at the PML4, through the physmap. `pt_root` is physical, so `PHYSMAP_P2V` it is.
* At each level, look at the entry for our address. If it isn't present, nothing maps `virt`, and we return `NULL`.
* At the PT level, the entry *is* the mapping. At the PD level with `PAGE_HUGE` set, it's a 2 MiB page and the walk ends there too.
* Otherwise, the entry points at the next table down. `PT_ENTRY_ADDR` strips the flag bits off (it's just `& ADDR_MASK`), leaving the physmap to turn it into a pointer.

`*level` always says where the walk stopped, even on a miss. This is more useful than it looks. If the walk stops at level 1 because the PDPT entry is empty, then the whole 1 GiB that entry would have covered is unmapped. A loop scanning a range can skip all of it in one go, as we'll see in `release`.

And this is the payoff for the physmap, once again. Every table, at every level, is just a physical page. Since the physmap reaches every physical page, the walk needs no special mappings and no recursive tricks. It is also the reason `QEMU_DUMP_PML4` only works once the physmap exists.

### Mapping One Page

`map_one` walks the tables the same way, but creates any missing table instead of stopping:

```c
static vmm_status_t map_one(uint64_t pt_root, uint64_t phys, uintptr_t virt, uint64_t pt_flags, int level, bool user) {
    uint64_t* table = (uint64_t*)PHYSMAP_P2V(pt_root);

    for (int l = 0; l < level; l++) {
        uint64_t* e = &table[index_at(virt, l)];
        if (!(*e & PAGE_PRESENT)) {
            uint64_t t = vmm_alloc_page_table();
            if (!t) return VMM_ERR_NO_MEMORY;
            *e = t | PAGE_PRESENT | PAGE_WRITABLE | (user ? PAGE_USER : 0);
        } else if (*e & PAGE_HUGE) {
            return VMM_ERR_ALREADY_MAPPED;
        }
        table = (uint64_t*)PHYSMAP_P2V(PT_ENTRY_ADDR(*e));
    }

    uint64_t* e = &table[index_at(virt, level)];
    if (*e & PAGE_PRESENT) return VMM_ERR_ALREADY_MAPPED;

    *e = (phys & ADDR_MASK & ~(span_at(level) - 1)) | pt_flags | (level == 2 ? PAGE_HUGE : 0);
    return VMM_OK;
}
```

`level` says where the mapping should end: `3` for a normal 4 KiB page, `2` for a 2 MiB one. The loop walks down to that level. Whenever it finds a missing table on the way, it makes one on the spot, which is what people mean by allocating page tables on the fly. The address space starts out almost empty and grows tables only where something actually gets mapped.

A new table is one page from the PMM, zeroed:

```c
uint64_t vmm_alloc_page_table(void) {
    uint64_t phys = 0;
    if (pmm_alloc(PAGE_SIZE, &phys) != PMM_OK) {
        return 0;
    }

    zero_page((void*)PHYSMAP_P2V(phys));

    return phys;
}
```

The zeroing is not optional, because the PMM hands out whatever was in that page before. If an old byte pattern happens to have bit 0 set in some entry, the CPU sees a present entry pointing at garbage, and now a random address in your kernel maps to a random physical page. `zero_page` is just `kmemset` hard-wired to exactly one page.

A few things in `map_one` need explaining:

* Every intermediate table entry on the way down gets `PAGE_PRESENT | PAGE_WRITABLE`, regardless of what we are mapping. This is fine, because the CPU combines the permissions of *every* level, and the strictest one wins. A read-only page under a writable PD is still read-only. The real permissions live in the final entry. The levels above just have to not get in the way.
* `PAGE_USER` is the exception, because the same "strictest wins" rule means a user page under a table without `PAGE_USER` is unreachable from ring 3. For user mappings, the new intermediate tables get `PAGE_USER` too. Kernel mappings never do.
* If we're walking down and find a 2 MiB page where we expected a table, someone already mapped this whole 2 MiB. We can't put a 4 KiB page "inside" it, so it's `VMM_ERR_ALREADY_MAPPED`.
* The address gets rounded to the page size, which for a 2 MiB page means `~(span_at(2) - 1)` clears the low 21 bits. The hardware expects a huge page's physical address to be 2 MiB aligned, and garbage in those bits means something else entirely to the CPU.

Let's watch it build tables from nothing. Take a brand new process, whose PML4 is completely empty, and map its very first page at `0x400000`. This is what `virt_breakdown.py` says about that address and the one right after it:

```
> Enter address: 0x400000
  PML4 Index : 0x0000 (0)
  PDPT Index : 0x0000 (0)
  PD   Index : 0x0002 (2)
  PT   Index : 0x0000 (0)

> Enter address: 0x401000
  PML4 Index : 0x0000 (0)
  PDPT Index : 0x0000 (0)
  PD   Index : 0x0002 (2)
  PT   Index : 0x0001 (1)
```

`map_one(root, phys, 0x400000, flags, 3, true)`:

1. `l = 0`: `PML4[0]` is empty. Allocate a table, that's our PDPT. `PML4[0] = PDPT | P | W | U`.
2. `l = 1`: `PDPT[0]` is empty. Allocate a table, that's our PD. `PDPT[0] = PD | P | W | U`.
3. `l = 2`: `PD[2]` is empty. Allocate a table, that's our PT. `PD[2] = PT | P | W | U`.
4. The loop ends at `level = 3`. `PT[0]` is empty, so `PT[0] = phys | flags`. Done.

Three new page tables for one page of memory. Ouch.

But now map `0x401000`, which has the same PML4, PDPT and PD index as before. All three tables are already there, the loop walks straight through them, and only `PT[1]` gets written. In fact, the next 510 pages after that cost nothing extra either, until we cross into the next 2 MiB and need a second PT. The first page in a region is expensive, and everything around it rides along for free.

### Unmapping One Page

Unmapping has two jobs that mapping didn't have. It must tell the CPU to forget the old translation, and it should also clean up tables that end up empty.

```c
static uint64_t unmap_one(uint64_t pt_root, uintptr_t virt, size_t* size) {
    uint64_t* path[4];
    uint64_t* table = (uint64_t*)PHYSMAP_P2V(pt_root);
    int l = 0;
    *size = 0;

    for (;; l++) {
        path[l] = table;
        uint64_t e = table[index_at(virt, l)];
        if (!(e & PAGE_PRESENT)) return 0;
        if (l == 3 || (l == 2 && (e & PAGE_HUGE))) break;
        table = (uint64_t*)PHYSMAP_P2V(PT_ENTRY_ADDR(e));
    }

    *size = span_at(l);
    uint64_t phys = PT_ENTRY_ADDR(path[l][index_at(virt, l)]) & ~(*size - 1);
    path[l][index_at(virt, l)] = 0;
    invlpg((void*)virt);

    // The higher half's PML4 entries are copied into every process, so those never go
    int floor = virt >= PHYSMAP_VIRTUAL_BASE ? 1 : 0;
    for (; l > floor && table_empty(path[l]); l--) {
        pmm_free(PHYSMAP_V2P((uintptr_t)path[l]), PAGE_SIZE);
        path[l - 1][index_at(virt, l - 1)] = 0;
    }

    return phys;
}
```

**What's happening here:**

* The same walk as before, except it remembers every table it passed in `path`. We'll need them on the way back up.
* Once we find the mapping, we note the physical page and its size (4 KiB or 2 MiB) to return to the caller, then clear the entry.
* `invlpg`. Then there is the TLB, the CPU's cache of recent translations. Clearing an entry in memory doesn't clear the TLB's copy of it. Until that copy gets evicted, the CPU would keep translating `virt` to a page we might have already handed to someone else. `flush_tlb` would fix that by throwing out *every* cached translation. `invlpg` is a single instruction that throws out just the one for `virt`, which is a lot cheaper when you're unmapping one page.
* Then we walk back up. If the table we just cleared an entry in is now completely empty, nobody needs it anymore. Free it to the PMM, and clear the entry in the parent that pointed at it. Then check the parent, and so on.

`table_empty` scans the 512 entries of a table for a present bit.

Back to our fresh process, with `0x400000` and `0x401000` mapped. Unmap `0x401000` first:

1. The walk records `path = [PML4, PDPT, PD, PT]` and stops at `l = 3`. Clear `PT[1]`, `invlpg(0x401000)`.
2. Is the PT empty? No, `PT[0]` still maps `0x400000`. Stop.

Now unmap `0x400000`:

1. Clear `PT[0]`, `invlpg(0x400000)`.
2. `l = 3`: the PT is empty now. Free it, clear `PD[2]`.
3. `l = 2`: the PD is empty now too. Free it, clear `PDPT[0]`.
4. `l = 1`: same story. Free the PDPT, clear `PML4[0]`.
5. `l = 0`: that's `floor`, stop. The PML4 itself belongs to the process and stays.

The process is back to an empty PML4, as if those two pages had never existed, with the three tables from the mapping trace all back in the PMM.

And then there's `floor`. For lower half addresses it's `0`, and the cleanup may go all the way up, like in the trace. For higher half addresses it's `1`, stopping the cleanup before it frees a PDPT, so a PML4 entry is never cleared.

>[!TIP]
> Keep an eye on this `floor` variable.
>
> In the trace above, freeing that PDPT and clearing `PML4[0]` was perfectly fine. So why on earth would doing the exact same thing in the higher half be a problem? A table is a table, and an empty one is wasting a page.
>
> The answer has to do with the kernel window we parked in the last 2 GiB of the address space for no apparent reason. Both have the same cause, and both make sense the moment a second address space exists.

There's one more walker, `phys_of`, which answers "what physical address does `virt` map to?" for `vmm_get_physical`. It's a `walk`, plus the offset inside the page: `(PT_ENTRY_ADDR(*e) & ~(span - 1)) + (virt & (span - 1))`. Works the same for 4 KiB and 2 MiB pages, because `span` comes from the level the walk stopped at.

### Mapping Runs, and Huge Pages

Real allocations are rarely one page, and `map_run` maps a whole range. This is where 2 MiB pages come in:

```c
static vmm_status_t map_run(vmm_ctx* vmm, uint64_t phys, uintptr_t virt, size_t length, size_t flags, bool huge) {
    uint64_t pt_flags = vmm_convert_vm_flags(flags);
    bool user = !vmm->is_kernel && (flags & VM_FLAG_USER);

    for (size_t off = 0; off < length; ) {
        bool big = huge && !((virt + off) & (PAGE_2MB - 1)) && !((phys + off) & (PAGE_2MB - 1)) &&
                   length - off >= PAGE_2MB;
        vmm_status_t st = map_one(vmm->public.pt_root, phys + off, virt + off, pt_flags, big ? 2 : 3, user);
        if (st != VMM_OK) {
            size_t sz;
            for (size_t rb = 0; rb < off; ) {
                unmap_one(vmm->public.pt_root, virt + rb, &sz);
                rb += sz ? sz : PAGE_SIZE;
            }
            return st;
        }
        off += big ? PAGE_2MB : PAGE_SIZE;
    }
    return VMM_OK;
}
```

At every step, `map_run` checks whether it can take a 2 MiB step instead of a 4 KiB one. We only use one when the virtual address is 2 MiB aligned, the physical address is 2 MiB aligned, and there's at least 2 MiB left to map. If all three hold, one PD entry maps the next 2 MiB. Otherwise, we map a normal 4 KiB page.

We bother for the same reason the physmap used them. A 2 MiB page replaces an entire PT, so a 64 MiB allocation needs 32 PD entries instead of 32 PTs holding 16,384 entries. There's a second win we didn't care about back then. The TLB caches one translation per page, whatever its size. One TLB entry for 2 MiB instead of 512 of them means far fewer misses when a program sweeps through a big buffer.

If any step fails halfway (out of memory for a table, or an existing mapping in the way), the inner loop unmaps everything this call mapped so far. It's all or nothing, because a half-mapped range would be a nightmare to clean up for whoever called us.

The `huge` argument lets callers turn 2 MiB pages off completely (some of them will want to). More on who and why in a moment.


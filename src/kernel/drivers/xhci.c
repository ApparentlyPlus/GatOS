/*
 * xhci.c - eXtensible Host Controller Interface Driver
 *
 * Reference: the xHCI specification (rev 1.1) and the Linux kernel's xHCI driver
 * (drivers/usb/host/, GPL-2.0). The Intel port routing sequence in bios_handoff()
 * follows usb_enable_intel_xhci_ports() in drivers/usb/host/pci-quirks.c.
 *
 * Author: u/ApparentlyPlus
 */

#include <kernel/caps.h>
#include <kernel/drivers/xhci.h>
#include <kernel/drivers/pci.h>
#include <kernel/drivers/usb.h>
#include <kernel/drivers/input.h>
#include <kernel/drivers/keyboard.h>
#include <kernel/memory/pmm.h>
#include <kernel/memory/vmm.h>
#include <kernel/memory/heap.h>
#include <arch/x86_64/memory/paging.h>
#include <arch/x86_64/cpu/interrupts.h>
#include <kernel/sys/apic.h>
#include <kernel/sys/spinlock.h>
#include <kernel/sys/timers.h>
#include <kernel/sys/scheduler.h>
#include <kernel/debug.h>
#include <klibc/string.h>
#include <kernel/sys/panic.h>

// Dead weight without USB keyboard support, see GATA_KBD_EXTERNAL/GATA_KBD_HOTPLUG in caps.h.
// xhci_hotplug_init is nested-gated on HOTPLUG alone: it's the only part calling into process.c,
// which needs THREADS (implied by HOTPLUG, not by EXTERNAL).
#if defined(GATA_KBD_EXTERNAL) || defined(GATA_KBD_HOTPLUG)

static xhci_hc_t *hcs[16];
static int hc_cnt = 0;

// New additions here, hehehe
// These are used for a monitor thread that handles hot plug events
static process_t *hotplug_proc = NULL;
static thread_t *hotplug_thread = NULL;
static tty_t *hotplug_tty = NULL;
static volatile bool worker_idle = false;

static inline uint32_t cr32(xhci_hc_t *hc, uint32_t o) { return *(volatile uint32_t *)(hc->cap + o); }
static inline uint8_t cr8 (xhci_hc_t *hc, uint32_t o) { return *(volatile uint8_t *)(hc->cap + o); }
static inline uint32_t or32(xhci_hc_t *hc, uint32_t o) { return *(volatile uint32_t *)(hc->op + o); }
static inline void ow32(xhci_hc_t *hc, uint32_t o, uint32_t v) { *(volatile uint32_t *)(hc->op + o) = v; }
static inline void ow64(xhci_hc_t *hc, uint32_t o, uint64_t v) { ow32(hc, o, (uint32_t)v); ow32(hc, o + 4, (uint32_t)(v >> 32)); }
static inline uint32_t rr32(xhci_hc_t *hc, uint32_t o) { return *(volatile uint32_t *)(hc->rt + o); }
static inline void rw32(xhci_hc_t *hc, uint32_t o, uint32_t v) { *(volatile uint32_t *)(hc->rt + o) = v; }
static inline void rw64(xhci_hc_t *hc, uint32_t o, uint64_t v) { rw32(hc, o, (uint32_t)v); rw32(hc, o + 4, (uint32_t)(v >> 32)); }
static inline uint32_t ir32(xhci_hc_t *hc, uint32_t r) { return rr32(hc, XHCI_IR0 + r); }
static inline void iw32(xhci_hc_t *hc, uint32_t r, uint32_t v) { rw32(hc, XHCI_IR0 + r, v); }
static inline void iw64(xhci_hc_t *hc, uint32_t r, uint64_t v) { rw64(hc, XHCI_IR0 + r, v); }
static inline void dbw (xhci_hc_t *hc, uint32_t s, uint32_t v) {
    __asm__ volatile("" ::: "memory");
    *(volatile uint32_t *)(hc->db + s) = v;
}

/*
 * assert_dma_clean - Panics if the DMA memory overlaps the kernel image
 */
static void assert_dma_clean(uint64_t phys, size_t sz, const char *name) {
    uint64_t kstart = kmem->kstart;
    uint64_t kend = kmem->kend;
    uint64_t end = phys + sz;
    if (!(end <= kstart || phys >= kend)) {
        panicf("[XHCI] DMA %s overlaps kernel image: [0x%lx..0x%lx) vs [0x%lx..0x%lx)\n",
               name, phys, end, kstart, kend);
    }
}

/*
 * dma_alloc - Allocates contiguous physical memory for DMA and returns its virtual address
 */
static void *dma_alloc(xhci_hc_t *hc, size_t sz, uint64_t *phys) {
    sz = align_up(sz, PAGE_SIZE);
    if (pmm_alloc(sz, phys) != PMM_OK)
        panicf("[XHCI] DMA OOM (%zu bytes)\n", sz);
    if (!hc->ac64 && *phys >= 0x100000000ULL)
        panicf("[XHCI] DMA alloc returned >4GiB (0x%lx) on 32-bit controller\n", *phys);
    void *v = (void *)PHYSMAP_P2V(*phys);
    kmemset(v, 0, sz);
    assert_dma_clean(*phys, sz, "alloc");
    return v;
}

/*
 * ring_init - set up a TRB ring, the Link TRB at the tail keeps it circular
 */
static void ring_init(xhci_hc_t *hc, ring_t *r, uint32_t cnt) {
    r->trbs = dma_alloc(hc, cnt * sizeof(trb_t), &r->phys);
    r->enq = r->deq = 0;
    r->cyc = 1;
    trb_t *link = &r->trbs[cnt - 1];
    link->dw0 = (uint32_t)r->phys;
    link->dw1 = (uint32_t)(r->phys >> 32);
    link->dw2 = 0;
    link->ctrl = TRB_TYPE(TRB_LINK) | TRB_TC | r->cyc;
}

/*
 * enq - post a TRB to a ring, wrapping with a Link at [cnt-1]
 */
static void enq(ring_t *r, uint32_t cnt, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t c) {
    trb_t *t = &r->trbs[r->enq];
    t->dw0 = d0;
    t->dw1 = d1;
    t->dw2 = d2;
    __asm__ volatile("" ::: "memory");
    t->ctrl = c | (r->cyc ? TRB_C : 0);
    if (++r->enq == cnt - 1) {
        trb_t *l = &r->trbs[cnt - 1];
        l->ctrl = TRB_TYPE(TRB_LINK) | TRB_TC | (r->cyc ? TRB_C : 0);
        r->cyc ^= 1;
        r->enq = 0;
    }
}

/*
 * evt_init - Initializes the event ring and event ring segment table for the host controller
 */
static void evt_init(xhci_hc_t *hc) {
    hc->evt.trbs = dma_alloc(hc, ERING_SZ * sizeof(trb_t), &hc->evt.phys);
    hc->evt.deq = 0;
    hc->evt.cyc = 1;
    hc->erst = dma_alloc(hc, sizeof(erst_t), &hc->erst_phys);
    hc->erst[0].base = hc->evt.phys;
    hc->erst[0].size = ERING_SZ;
    iw32(hc, IR_IMOD, 0);
    iw32(hc, IR_ERSTSZ, 1);
    iw64(hc, IR_ERDP_LO, hc->evt.phys | ERDP_EHB);
    iw64(hc, IR_ERSTBA_LO, hc->erst_phys);
    iw32(hc, IR_IMAN, ir32(hc, IR_IMAN) | IMAN_IE | IMAN_IP);
}

/*
 * deq - pop next event if the cycle bit matches, also caller must flush ERDP after draining
 */
static trb_t *deq(xhci_hc_t *hc) {
    trb_t *t = &hc->evt.trbs[hc->evt.deq];
    __asm__ volatile("" ::: "memory");
    if ((t->ctrl & TRB_C) != (uint32_t)hc->evt.cyc) return NULL;
    if (++hc->evt.deq >= ERING_SZ) {
        hc->evt.deq = 0;
        hc->evt.cyc ^= 1;
    }
    return t;
}

/*
 * flush_erdp - Write the current dequeue pointer back to the hardware and clear EHB
 */
static void flush_erdp(xhci_hc_t *hc) {
    iw64(hc, IR_ERDP_LO, (hc->evt.phys + hc->evt.deq * sizeof(trb_t)) | ERDP_EHB);
}

/*
 * wait_ev_poll - Busy poll fallback used before the scheduler is active
 */
static trb_t wait_ev_poll(xhci_hc_t *hc, uint8_t type, uint32_t tmo) {
    xhci_completion_t *comp = (type == TRB_EV_CMD) ? &hc->cmd_comp : &hc->xfer_comp;
    trb_t res = {0};
    uint64_t dl = get_uptime_ms() + tmo;
    while (get_uptime_ms() < dl) {
        if (comp->done) return comp->result;
        bool was = spinlock_acquire(&hc->lock);
        trb_t *t = deq(hc);
        if (t) {
            uint8_t ty = GET_TYPE(t->ctrl);
            res = *t;
            flush_erdp(hc);
            spinlock_release(&hc->lock, was);
            ow32(hc, XHCI_STS, STS_EINT);
            iw32(hc, IR_IMAN, ir32(hc, IR_IMAN) | IMAN_IP);
            if (ty == type && (ty != TRB_EV_XFER || (GET_SLOT(res.ctrl) == comp->slot && GET_EP(res.ctrl) == comp->ep)))
                return res;
            kmemset(&res, 0, sizeof(res));
        } else {
            spinlock_release(&hc->lock, was);
        }
        __asm__ volatile("pause");
    }
    return res;
}

/*
 * prepare_wait - Clear the completion slot BEFORE ringing the doorbell
 * Author's Note: Call before enq and dbw for any command that expects an event
 */
static void prepare_wait(xhci_hc_t *hc, uint8_t type, uint8_t slot, uint8_t ep) {
    xhci_completion_t *comp = (type == TRB_EV_CMD) ? &hc->cmd_comp : &hc->xfer_comp;
    bool iflag = intr_save();
    comp->done = 0;
    comp->waiter = NULL;
    comp->slot = slot;
    comp->ep = ep;
    kmemset(&comp->result, 0, sizeof(comp->result));
    intr_restore(iflag);
}

/*
 * wait_ev - Wait for an xHCI event TRB of the given type
 */
static trb_t wait_ev(xhci_hc_t *hc, uint8_t type, uint32_t tmo) {
    if (!sched_active()) {
        return wait_ev_poll(hc, type, tmo);
    }

    xhci_completion_t *comp = (type == TRB_EV_CMD) ? &hc->cmd_comp : &hc->xfer_comp;

    bool iflag = intr_save();

    // Check if the event was already posted by an interrupt handler before we went to sleep
    if (comp->done) {
        trb_t r = comp->result;
        intr_restore(iflag);
        return r;
    }
    comp->waiter = sched_current();
    comp->waiter->state = T_BLOCKED;
    intr_restore(iflag);

    sched_yield();

    if (comp->done)
        return comp->result;

    // Safety fallback, go and poll brrrr
    return wait_ev_poll(hc, type, tmo);
}

/*
 * bios_handoff - hand off xHCI ownership from BIOS, also reroutes Intel USB2 ports to xHCI
 */
static void bios_handoff(xhci_hc_t *hc, pci_dev_t *pci) {
    // Intel Port Routing (Panther Point / Lynx Point quirks)
    // Routes switchable USB 2.0/3.0 ports from EHCI to xHCI

    // I am not really proud of this code xD
    if (pci->vendor_id == 0x8086) {
        uint32_t usb3_mask = pci_read32(pci, 0xDC);
        pci_write32(pci, 0xD8, usb3_mask);
        uint32_t usb2_mask = pci_read32(pci, 0xD4);
        pci_write32(pci, 0xD0, usb2_mask);
    }

    uint32_t xecp = HCC1_XECP(cr32(hc, XHCI_HCCPARAMS1));
    if (!xecp) return;
    uint8_t *cap = hc->cap + xecp * 4;
    for (int i = 0; i < 256; i++) {
        if (*cap == EXCAP_LEGACY) {
            volatile uint32_t *reg = (volatile uint32_t *)cap;
            *reg |= LEG_OS_SEM;
            for (int j = 0; j < 1000; j++) {
                if (!(*reg & LEG_BIOS_SEM)) break;
                sleep_ms(1);
            }
            if (*reg & LEG_BIOS_SEM) {
                LOGF("[XHCI] BIOS never let go, taking the controller anyway\n");
                *reg &= ~LEG_BIOS_SEM;
            }

            // Turn off every SMI source (bits 0, 4, 13-15) and ack the pending ones (29-31)
            volatile uint32_t *ctl = (volatile uint32_t *)(cap + 4);
            *ctl = (*ctl & ~((1u << 0) | (1u << 4) | (7u << 13))) | (7u << 29);
            return;
        }
        if (!cap[1]) break;
        cap += cap[1] * 4;
    }
}

/*
 * reset_hc - stop the HC then issue a full reset
 */
static bool reset_hc(xhci_hc_t *hc) {
    ow32(hc, XHCI_CMD, or32(hc, XHCI_CMD) & ~CMD_RS);
    for (int i = 0; i < 100; i++) {
        if (or32(hc, XHCI_STS) & STS_HCH) break;
        sleep_ms(1);
    }
    ow32(hc, XHCI_CMD, or32(hc, XHCI_CMD) | CMD_HCRST);
    for (int i = 0; i < 100; i++) {
        sleep_ms(1);
        if (!(or32(hc, XHCI_CMD) & CMD_HCRST) && !(or32(hc, XHCI_STS) & STS_CNR)) return true;
    }
    return false;
}

/*
 * start_hc - Starts the host controller by setting the run/stop bit and enabling interrupts
 */
static void start_hc(xhci_hc_t *hc) {
    ow32(hc, XHCI_CMD, or32(hc, XHCI_CMD) | CMD_RS | CMD_INTE | CMD_HSEE);
    for (int i = 0; i < 100; i++) {
        if (!(or32(hc, XHCI_STS) & STS_HCH)) break;
        sleep_ms(1);
    }
    for (int i = 0; i < 500; i++) {
        if (!(or32(hc, XHCI_STS) & STS_CNR)) return;
        sleep_ms(1);
    }
}

/*
 * cmd_slot - allocate a device slot, return slot_id or 0 on fail
 */
static uint8_t cmd_slot(xhci_hc_t *hc) {
    prepare_wait(hc, TRB_EV_CMD, 0, 0);
    enq(&hc->cmd, RING_SZ, 0, 0, 0, TRB_TYPE(TRB_EN_SLOT));
    dbw(hc, 0, 0);
    trb_t ev = wait_ev(hc, TRB_EV_CMD, 500);
    uint8_t cc = GET_CC(ev.dw2);
    uint8_t id = GET_SLOT(ev.ctrl);
    if (cc != CC_SUCCESS) LOGF("[XHCI] cmd_slot failed: cc=%u\n", cc);
    return cc == CC_SUCCESS ? id : 0;
}

/*
 * cmd_addr - address a slot, the controller sends SET_ADDRESS itself
 */
static bool cmd_addr(xhci_hc_t *hc, uint64_t ctx, uint8_t slot) {
    prepare_wait(hc, TRB_EV_CMD, 0, 0);
    enq(&hc->cmd, RING_SZ, (uint32_t)ctx, (uint32_t)(ctx >> 32), 0, TRB_TYPE(TRB_ADDR_DEV) | TRB_SLOT(slot));
    dbw(hc, 0, 0);
    trb_t ev = wait_ev(hc, TRB_EV_CMD, 500);
    uint8_t cc = GET_CC(ev.dw2);
    if (cc != CC_SUCCESS) LOGF("[XHCI] cmd_addr failed: cc=%u\n", cc);
    return cc == CC_SUCCESS;
}

/*
 * cmd_cfg - configure endpoints for a slot
 */
static bool cmd_cfg(xhci_hc_t *hc, uint64_t ctx, uint8_t slot) {
    prepare_wait(hc, TRB_EV_CMD, 0, 0);
    enq(&hc->cmd, RING_SZ, (uint32_t)ctx, (uint32_t)(ctx >> 32), 0, TRB_TYPE(TRB_CFG_EP) | TRB_SLOT(slot));
    dbw(hc, 0, 0);
    uint8_t cc = GET_CC(wait_ev(hc, TRB_EV_CMD, 500).dw2);
    if (cc != CC_SUCCESS) LOGF("[XHCI] cmd_cfg failed: cc=%u\n", cc);
    return cc == CC_SUCCESS;
}

/*
 * cmd_eval - evaluate context
 */
static bool cmd_eval(xhci_hc_t *hc, uint64_t ctx, uint8_t slot) {
    prepare_wait(hc, TRB_EV_CMD, 0, 0);
    enq(&hc->cmd, RING_SZ, (uint32_t)ctx, (uint32_t)(ctx >> 32), 0, TRB_TYPE(TRB_EVAL_CTX) | TRB_SLOT(slot));
    dbw(hc, 0, 0);
    uint8_t cc = GET_CC(wait_ev(hc, TRB_EV_CMD, 500).dw2);
    if (cc != CC_SUCCESS) LOGF("[XHCI] cmd_eval failed: cc=%u\n", cc);
    return cc == CC_SUCCESS;
}

/*
 * cmd_ep - Runs one endpoint command (Reset Endpoint, Set TR Dequeue) and waits for it
 */
static bool cmd_ep(xhci_hc_t *hc, uint32_t d0, uint32_t d1, uint8_t type, uint8_t slot, uint8_t dci) {
    prepare_wait(hc, TRB_EV_CMD, 0, 0);
    enq(&hc->cmd, RING_SZ, d0, d1, 0, TRB_TYPE(type) | TRB_EP(dci) | TRB_SLOT(slot));
    dbw(hc, 0, 0);
    uint8_t cc = GET_CC(wait_ev(hc, TRB_EV_CMD, 500).dw2);
    if (cc != CC_SUCCESS) LOGF("[XHCI] endpoint command %u on slot %u ep %u failed: cc=%u\n", type, slot, dci, cc);
    return cc == CC_SUCCESS;
}

/*
 * ep_halted - Reads an endpoint's state from the controller's output context
 */
static bool ep_halted(xhci_hc_t *hc, xhci_slot_t *s, uint8_t dci) {
    ep_ctx_t *e = (void *)((uint8_t *)PHYSMAP_P2V(s->out_phys) + hc->ctx_sz * dci);
    return EP_STATE(e->dw0) == EP_HALTED;
}

/*
 * recover_ep - Un-halts an endpoint and moves its dequeue pointer past everything already queued
 */
static bool recover_ep(xhci_hc_t *hc, xhci_slot_t *s, uint8_t dci, ring_t *r) {
    if (!ep_halted(hc, s, dci)) return true;
    if (!cmd_ep(hc, 0, 0, TRB_RESET_EP, s->id, dci)) return false;

    // The failed TD (and anything queued behind it) is dead, so restart at our enqueue pointer
    uint64_t deq = r->phys + r->enq * sizeof(trb_t);
    return cmd_ep(hc, (uint32_t)deq | r->cyc, (uint32_t)(deq >> 32), TRB_SET_DEQ, s->id, dci);
}

/*
 * get_ctrl - Gets the control context from the input context buffer
 */
static inline ctrl_ctx_t *get_ctrl(void *c) { return c; }

/*
 * get_slot - Gets the slot context from the input context buffer based on context size
 */
static inline slot_ctx_t *get_slot(xhci_hc_t *hc, void *c) { return (void *)((uint8_t *)c + hc->ctx_sz); }

/*
 * get_ep - Gets an endpoint context from the input context buffer
 */
static inline ep_ctx_t *get_ep(xhci_hc_t *hc, void *c, uint8_t i) { return (void *)((uint8_t *)c + hc->ctx_sz * (2 + i)); }

/*
 * ctrl_xfer - Performs a standard control transfer on the default control endpoint
 */
static int ctrl_xfer(xhci_hc_t *hc, xhci_slot_t *s, usb_setup_t *req, uint64_t buf) {
    bool in = req->bmRequestType & USB_DIR_IN;
    uint32_t d0, d1;
    kmemcpy(&d0, req, 4);
    kmemcpy(&d1, (uint8_t *)req + 4, 4);
    uint32_t trt = req->wLength ? (in ? 3 << 16 : 2 << 16) : 0;
    prepare_wait(hc, TRB_EV_XFER, s->id, 1);
    enq(&s->ep0, RING_SZ, d0, d1, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | trt);
    if (req->wLength) enq(&s->ep0, RING_SZ, (uint32_t)buf, (uint32_t)(buf >> 32), req->wLength, TRB_TYPE(TRB_DATA) | (in ? TRB_DIR_IN : 0));
    enq(&s->ep0, RING_SZ, 0, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (in && req->wLength ? 0 : TRB_DIR_IN));
    dbw(hc, s->id, 1);
    trb_t ev = wait_ev(hc, TRB_EV_XFER, 500);
    uint8_t cc = GET_CC(ev.dw2);
    if (cc != CC_SUCCESS && cc != CC_SHORT_PKT) {
        LOGF("[XHCI] ctrl_xfer failed: cc=%u req=0x%02x len=%u\n", cc, req->bRequest, req->wLength);
        // A STALL (an unsupported request, say) halts endpoint 0, and every later request would die too
        recover_ep(hc, s, 1, &s->ep0);
        return -1;
    }
    return req->wLength - (ev.dw2 & 0xFFFFFF);
}

/*
 * get_desc - Retrieves a USB descriptor from a device
 */
static int get_desc(xhci_hc_t *hc, xhci_slot_t *s, uint8_t ty, uint8_t idx, uint16_t len) {
    usb_setup_t r = { USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE, USB_REQ_GET_DESCRIPTOR, (uint16_t)((ty << 8) | idx), 0, len };
    return ctrl_xfer(hc, s, &r, hc->scratch_phys);
}

/*
 * set_cfg - Sets the active configuration for a USB device
 */
static int set_cfg(xhci_hc_t *hc, xhci_slot_t *s, uint8_t v) {
    usb_setup_t r = { USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE, USB_REQ_SET_CONFIGURATION, v, 0, 0 };
    return ctrl_xfer(hc, s, &r, 0);
}

/*
 * set_proto - Sets the HID protocol (e.g., Boot Protocol) for a specific interface
 */
static int set_proto(xhci_hc_t *hc, xhci_slot_t *s, uint8_t i, uint8_t p) {
    usb_setup_t r = { USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE, USB_HID_REQ_SET_PROTOCOL, p, i, 0 };
    return ctrl_xfer(hc, s, &r, 0);
}

/*
 * set_idle - Sets the idle rate for an interrupt IN endpoint on a HID device
 */
static int set_idle(xhci_hc_t *hc, xhci_slot_t *s, uint8_t i) {
    usb_setup_t r = { USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE, USB_HID_REQ_SET_IDLE, 0, i, 0 };
    return ctrl_xfer(hc, s, &r, 0);
}

/*
 * parse_cfg - Parses the configuration descriptor to find the keyboard interface and endpoint
 */
static bool parse_cfg(xhci_hc_t *hc, xhci_slot_t *s, uint8_t *buf, uint16_t len) {
    uint16_t p = 0;
    uint8_t iface = 0xFF;
    bool is_kbd = false;
    LOGF("[XHCI] Parsing config descriptor (len=%u)\n", len);
    while (p < len) {
        if (buf[p] < 2 || p + buf[p] > len) break;
        if (buf[p + 1] == USB_DESC_CONFIG) {
            s->cfg_val = ((usb_config_desc_t *)(buf + p))->bConfigurationValue;
        } else if (buf[p + 1] == USB_DESC_INTERFACE) {
            usb_interface_desc_t *id = (void *)(buf + p);
            is_kbd = id->bInterfaceClass == USB_CLASS_HID && id->bInterfaceSubClass == USB_HID_SUBCLASS_BOOT &&
                     id->bInterfaceProtocol == USB_HID_PROTOCOL_KEYBOARD;
            iface = id->bInterfaceNumber;
            LOGF("[XHCI]   iface %u: cls=%u sub=%u proto=%u\n", iface, id->bInterfaceClass, id->bInterfaceSubClass, id->bInterfaceProtocol);
        } else if (buf[p + 1] == USB_DESC_ENDPOINT) {
            usb_endpoint_desc_t *ed = (void *)(buf + p);
            if (is_kbd && (ed->bEndpointAddress & USB_EP_DIR_IN) && (ed->bmAttributes & 3) == USB_EP_TYPE_INTERRUPT) {
                LOGF("[XHCI]   Found interrupt IN endpoint 0x%02x\n", ed->bEndpointAddress);
                s->iface = iface;
                s->ep_addr = ed->bEndpointAddress;
                s->ep_mps = ed->wMaxPacketSize & 0x7FF;
                s->ep_ival = ed->bInterval;
                return true; 
            }
        }
        p += buf[p];
    }
    LOGF("[XHCI] No keyboard interface found in config descriptor\n");
    return false;
}

/*
 * get_mps - Returns the max packet size for the default control endpoint based on speed
 */
static uint16_t get_mps(uint8_t spd) {
    return (spd == SPD_SS || spd == SPD_SSP) ? 512 : (spd == SPD_LS ? 8 : 64);
}

static bool reset_port(xhci_hc_t *hc, uint8_t p) {
    uint32_t sc = or32(hc, XHCI_PORTSC(p));
    uint32_t safe_sc = sc & 0x0E00C200;
    ow32(hc, XHCI_PORTSC(p), safe_sc | PORT_RW1C);
    ow32(hc, XHCI_PORTSC(p), safe_sc | PORT_PR);
    for (int i = 0; i < 200; i++) {
        sleep_ms(1);
        sc = or32(hc, XHCI_PORTSC(p));
        if (sc & PORT_PRC) {
            safe_sc = sc & 0x0E00C200;
            ow32(hc, XHCI_PORTSC(p), safe_sc | PORT_PRC);
            return true;
        }
    }
    return false;
}

static void cmd_disable_slot(xhci_hc_t *hc, uint8_t slot_id);
static bool enum_hub(xhci_hc_t *hc, xhci_slot_t *hs);
static bool hub_port_status(xhci_hc_t *hc, xhci_slot_t *hs, uint8_t i, uint32_t *status);
static bool enum_dev(xhci_hc_t *hc, uint8_t p, uint8_t spd, uint32_t route_string, uint8_t root_hub_port, uint8_t tt_slot, uint8_t tt_port);

/*
 * xhci_route_child - Appends a hub port to a route string, one nibble per hub tier
 */
uint32_t xhci_route_child(uint32_t route, uint8_t port) {
    for (int shift = 0; shift < 20; shift += 4) {
        if (!(route & (0xFu << shift)))
            return route | ((uint32_t)(port > 15 ? 15 : port) << shift);
    }
    return route; // five hubs deep, USB does not allow more
}

/*
 * hub_port_status - GET_STATUS on a hub's downstream port, then clears the change bits we read
 */
static bool hub_port_status(xhci_hc_t *hc, xhci_slot_t *hs, uint8_t i, uint32_t *status) {
    usb_setup_t sts = { USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_OTHER, USB_REQ_GET_STATUS, 0, i, 4 };
    if (ctrl_xfer(hc, hs, &sts, hc->scratch_phys) != 4) return false;
    *status = *(uint32_t *)hc->scratch;

    // A change bit left set keeps the hub reporting this port forever, so clear every one we saw.
    // Each change bit has its own feature selector, and USB 3 hubs moved a few of them around
    static const uint8_t usb2_sel[8] = { 16, 17, 18, 19, 20, 0, 0, 0 };
    static const uint8_t usb3_sel[8] = { 16, 0, 0, 19, 20, 29, 25, 26 };
    const uint8_t *sel = (hs->spd == SPD_SS || hs->spd == SPD_SSP) ? usb3_sel : usb2_sel;
    for (int b = 0; b < 8; b++) {
        if (!(*status & (1u << (16 + b))) || !sel[b]) continue;
        usb_setup_t clr = { USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_OTHER, USB_REQ_CLEAR_FEATURE, sel[b], i, 0 };
        ctrl_xfer(hc, hs, &clr, 0);
    }
    return true;
}

/*
 * hub_attach - Resets a hub port with something on it and enumerates whatever is there
 */
static bool hub_attach(xhci_hc_t *hc, xhci_slot_t *hs, uint8_t i) {
    usb_setup_t rst = { USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_OTHER, USB_REQ_SET_FEATURE, 4 /* PORT_RESET */, i, 0 };
    ctrl_xfer(hc, hs, &rst, 0);
    sleep_ms(50);

    uint32_t status;
    if (!hub_port_status(hc, hs, i, &status) || !(status & 1)) return false;

    // A USB 3 hub's ports only carry SuperSpeed (bit 9 is its port power bit, not low speed)
    uint8_t dspd = SPD_FS;
    if (hs->spd == SPD_SS || hs->spd == SPD_SSP) dspd = SPD_SS;
    else if (status & (1 << 9)) dspd = SPD_LS;
    else if (status & (1 << 10)) dspd = SPD_HS;

    // Full and low speed devices behind a high speed hub talk through its transaction translator
    uint8_t tt_s = hs->tt_slot ? hs->tt_slot : (hs->spd == SPD_HS && dspd != SPD_HS ? hs->id : 0);
    uint8_t tt_p = hs->tt_slot ? hs->tt_port : (hs->spd == SPD_HS && dspd != SPD_HS ? i : 0);

    return enum_dev(hc, i, dspd, xhci_route_child(hs->route_string, i), hs->root_hub_port, tt_s, tt_p);
}

/*
 * enum_hub - Powers and enumerates the downstream ports of a configured hub
 */
static bool enum_hub(xhci_hc_t *hc, xhci_slot_t *hs) {
    for (uint8_t i = 1; i <= hs->hub_num_ports; i++) {
        usb_setup_t pwr = { USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_OTHER, USB_REQ_SET_FEATURE, 8 /* PORT_POWER */, i, 0 };
        ctrl_xfer(hc, hs, &pwr, 0);
    }
    sleep_ms(50);

    bool any_kbd = false;
    for (uint8_t i = 1; i <= hs->hub_num_ports; i++) {
        uint32_t status;
        if (hub_port_status(hc, hs, i, &status) && (status & 1) && hub_attach(hc, hs, i))
            any_kbd = true;
    }
    return any_kbd;
}

/*
 * enum_dev - Enumerates a generic USB device or hub, configuring its slot and endpoints
 */
static bool enum_dev(xhci_hc_t *hc, uint8_t p, uint8_t spd, uint32_t route_string, uint8_t root_hub_port, uint8_t tt_slot, uint8_t tt_port) {
    uint8_t slot_id = cmd_slot(hc);
    if (!slot_id) return false;

    xhci_slot_t *s = &hc->dev_slots[slot_id];
    kmemset(s, 0, sizeof(*s));
    s->id = slot_id;
    s->port = p;
    s->spd = spd;
    s->route_string = route_string;
    s->root_hub_port = root_hub_port;
    s->tt_slot = tt_slot;
    s->tt_port = tt_port;

    LOGF("[XHCI] slot %u: enum start (spd=%u route=%x rport=%u tt=%u:%u)\n", slot_id, spd, route_string, root_hub_port, tt_slot, tt_port);

    s->out_phys = 0;
    void *out = dma_alloc(hc, PAGE_SIZE, &s->out_phys);
    hc->dcbaa[s->id] = s->out_phys;
    ring_init(hc, &s->ep0, RING_SZ);

    uint64_t in_phys = 0;
    void *in = dma_alloc(hc, PAGE_SIZE, &in_phys);
    ctrl_ctx_t *c = get_ctrl(in);
    c->add = 3;
    slot_ctx_t *sc = get_slot(hc, in);
    sc->dw0 = SLOT_SPD(spd) | SLOT_CTX_ENT(1) | (route_string & 0xFFFFF);
    sc->dw1 = SLOT_PORT(root_hub_port);
    if (tt_slot) {
        sc->dw2 = (tt_slot) | (tt_port << 8);
    }

    ep_ctx_t *e0 = get_ep(hc, in, 0);
    uint16_t mps = get_mps(spd);
    e0->dw1 = EP_CERR(3) | EP_TYPE(EP_CTRL) | EP_PKT(mps);
    e0->deq_lo = (uint32_t)s->ep0.phys | EP_DCS;
    e0->deq_hi = (uint32_t)(s->ep0.phys >> 32);
    e0->dw4 = EP_AVG(8);

    bool is_ss = (spd == SPD_SS || spd == SPD_SSP);
    if (!cmd_addr(hc, in_phys, s->id)) goto fail;

    sleep_ms(50);

    // A full speed EP0 can be 8, 16, 32 or 64 bytes, and the first 8 bytes of the descriptor say which
    if (get_desc(hc, s, USB_DESC_DEVICE, 0, 8) < 8) goto fail;
    usb_device_desc_t *dd = (void *)hc->scratch;

    uint16_t real_mps = is_ss ? (1 << dd->bMaxPacketSize0) : dd->bMaxPacketSize0;
    if (real_mps != mps) {
        kmemset(in, 0, PAGE_SIZE);
        c->add = 2;
        e0->dw1 = EP_CERR(3) | EP_TYPE(EP_CTRL) | EP_PKT(real_mps);
        e0->deq_lo = (uint32_t)s->ep0.phys | EP_DCS;
        e0->deq_hi = (uint32_t)(s->ep0.phys >> 32);
        e0->dw4 = EP_AVG(8);
        cmd_eval(hc, in_phys, s->id);
    }

    if (get_desc(hc, s, USB_DESC_DEVICE, 0, 18) < 18) goto fail;
    LOGF("[XHCI] slot %u: dev vid=0x%04x pid=0x%04x cls=%u\n", s->id, dd->idVendor, dd->idProduct, dd->bDeviceClass);

    if (dd->bDeviceClass == 9) {
        int n = get_desc(hc, s, USB_DESC_CONFIG, 0, 9);
        if (n < 9) goto fail;
        uint16_t total_len = ((usb_config_desc_t *)hc->scratch)->wTotalLength;
        if (total_len > 2048) total_len = 2048;
        n = get_desc(hc, s, USB_DESC_CONFIG, 0, total_len);
        if (n <= 0) goto fail;

        // Find the hub's interrupt IN endpoint for status change notifications
        uint8_t *buf = hc->scratch;
        uint16_t p = 0;
        uint8_t hub_ep_addr = 0, hub_ep_ival = 0;
        uint16_t hub_ep_mps = 0;
        uint8_t cfg_val = ((usb_config_desc_t *)buf)->bConfigurationValue;
        while (p < (uint16_t)n) {
            if (buf[p] < 2 || p + buf[p] > (uint16_t)n) break;
            if (buf[p + 1] == USB_DESC_ENDPOINT) {
                usb_endpoint_desc_t *ed = (void *)(buf + p);
                if ((ed->bEndpointAddress & USB_EP_DIR_IN) && (ed->bmAttributes & 3) == USB_EP_TYPE_INTERRUPT) {
                    hub_ep_addr = ed->bEndpointAddress;
                    hub_ep_mps = ed->wMaxPacketSize & 0x7FF;
                    hub_ep_ival = ed->bInterval;
                    break;
                }
            }
            p += buf[p];
        }
        if (set_cfg(hc, s, cfg_val) < 0) goto fail;

        // A USB 3 hub has to be told how deep it sits, so it knows which route string nibble is its own
        if (is_ss) {
            uint16_t depth = 0;
            for (uint32_t r = s->route_string; r; r >>= 4) depth++;
            usb_setup_t sd = { USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_DEVICE, 12 /* SET_HUB_DEPTH */, depth, 0, 0 };
            if (ctrl_xfer(hc, s, &sd, 0) < 0) goto fail;
        }

        // The hub descriptor has the port count, and the TT think time for high speed hubs
        usb_setup_t req_hub = { USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_DEVICE, USB_REQ_GET_DESCRIPTOR, (uint16_t)(0x29 << 8), 0, 8 };
        if (is_ss) req_hub.wValue = 0x2A << 8;
        if (ctrl_xfer(hc, s, &req_hub, hc->scratch_phys) < 5) {
            LOGF("[XHCI] slot %u: failed to get hub descriptor\n", s->id);
            goto fail;
        }
        s->hub_num_ports = hc->scratch[2] > 15 ? 15 : hc->scratch[2];
        uint16_t hub_chars = hc->scratch[3] | (hc->scratch[4] << 8);
        LOGF("[XHCI] Hub slot %u has %u ports\n", s->id, s->hub_num_ports);

        // The controller has to know this is a hub before anything behind it gets an address
        kmemset(in, 0, PAGE_SIZE);
        c = get_ctrl(in);
        c->add = 1;
        slot_ctx_t *hsc = get_slot(hc, in);
        kmemcpy(hsc, (void *)PHYSMAP_P2V(s->out_phys), hc->ctx_sz);
        hsc->dw0 |= SLOT_HUB;
        hsc->dw1 = (hsc->dw1 & ~(0xFFu << 24)) | SLOT_NPORTS(s->hub_num_ports);
        if (spd == SPD_HS) hsc->dw2 = (hsc->dw2 & ~(3u << 16)) | SLOT_TTT(hub_chars >> 5);

        if (hub_ep_addr && hub_ep_mps) {
            s->ep_addr = hub_ep_addr;
            s->ep_mps = hub_ep_mps;
            s->ep_ival = hub_ep_ival;
            s->ep_idx = (hub_ep_addr & 0xF) * 2 + 1;
            ring_init(hc, &s->intr, RING_SZ);
            s->hid_buf = dma_alloc(hc, PAGE_SIZE, &s->hid_phys);

            c->add |= 1u << s->ep_idx;
            hsc->dw0 = (hsc->dw0 & ~(0x1F << 27)) | SLOT_CTX_ENT(s->ep_idx);

            ep_ctx_t *ei = get_ep(hc, in, s->ep_idx - 1);
            uint8_t iv = 0;
            if (spd == SPD_FS || spd == SPD_LS) {
                uint8_t b = hub_ep_ival;
                if (b == 0) b = 1;
                uint8_t msb = 0;
                while (b > 1) { msb++; b >>= 1; }
                iv = msb + 3;
            } else {
                iv = hub_ep_ival ? hub_ep_ival - 1 : 0;
            }
            ei->dw0 = EP_IVAL(iv);
            ei->dw1 = EP_CERR(3) | EP_TYPE(EP_INTR_IN) | EP_PKT(hub_ep_mps);
            ei->deq_lo = (uint32_t)s->intr.phys | EP_DCS;
            ei->deq_hi = (uint32_t)(s->intr.phys >> 32);
            ei->dw4 = EP_AVG(1) | EP_ESIT(hub_ep_mps);
        }
        if (!cmd_cfg(hc, in_phys, s->id)) goto fail;
        s->is_hub = true;

        bool kbd = enum_hub(hc, s);

        // Arm the status change endpoint last, so it only reports changes after the first scan
        if (s->ep_idx) {
            s->active = true;
            enq(&s->intr, RING_SZ, (uint32_t)s->hid_phys, (uint32_t)(s->hid_phys >> 32), hub_ep_mps,
                TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_INTR(0));
            dbw(hc, s->id, s->ep_idx);
            LOGF("[XHCI] hub slot %u: SC endpoint armed (ep_idx=%u)\n", s->id, s->ep_idx);
        }

        pmm_free(in_phys, PAGE_SIZE);
        return kbd;
    }

    int n = get_desc(hc, s, USB_DESC_CONFIG, 0, 9);
    if (n < 9) goto fail;

    uint16_t total_len = ((usb_config_desc_t *)hc->scratch)->wTotalLength;
    if (total_len > 2048) total_len = 2048;

    n = get_desc(hc, s, USB_DESC_CONFIG, 0, total_len);
    if (n <= 0 || !parse_cfg(hc, s, hc->scratch, n)) goto fail;

    ring_init(hc, &s->intr, RING_SZ);
    s->ep_idx = (s->ep_addr & 0xF) * 2 + 1;

    kmemset(in, 0, PAGE_SIZE);
    c->add = 1 | (1 << s->ep_idx);
    kmemcpy(get_slot(hc, in), (void *)PHYSMAP_P2V(s->out_phys), hc->ctx_sz);
    get_slot(hc, in)->dw0 = (get_slot(hc, in)->dw0 & ~(0x1F << 27)) | SLOT_CTX_ENT(s->ep_idx);

    ep_ctx_t *ei = get_ep(hc, in, s->ep_idx - 1);
    uint8_t iv = 0;
    if (spd == SPD_FS || spd == SPD_LS) {
        uint8_t b = s->ep_ival;
        if (b == 0) b = 1;
        uint8_t msb = 0;
        while (b > 1) { msb++; b >>= 1; }
        iv = msb + 3;
    } else {
        iv = s->ep_ival ? s->ep_ival - 1 : 0;
    }
    ei->dw0 = EP_IVAL(iv);
    ei->dw1 = EP_CERR(3) | EP_TYPE(7) | EP_PKT(s->ep_mps);
    ei->deq_lo = (uint32_t)s->intr.phys | EP_DCS;
    ei->deq_hi = (uint32_t)(s->intr.phys >> 32);
    ei->dw4 = EP_AVG(8) | EP_ESIT(s->ep_mps);

    // The controller has to accept the endpoints before the device is told to use them
    if (!cmd_cfg(hc, in_phys, s->id)) goto fail;
    if (set_cfg(hc, s, s->cfg_val) < 0) goto fail;
    set_proto(hc, s, s->iface, USB_HID_PROTOCOL_BOOT);
    set_idle(hc, s, s->iface);

    s->hid_buf = dma_alloc(hc, PAGE_SIZE, &s->hid_phys);
    s->led_buf = dma_alloc(hc, PAGE_SIZE, &s->led_phys);
    pmm_free(in_phys, PAGE_SIZE);
    s->active = true;
    return true;

fail:
    cmd_disable_slot(hc, s->id);
    hc->dcbaa[s->id] = 0;
    if (in_phys) pmm_free(in_phys, PAGE_SIZE);
    if (s->ep0.phys) pmm_free(s->ep0.phys, PAGE_SIZE);
    if (s->intr.phys) pmm_free(s->intr.phys, PAGE_SIZE);
    if (s->out_phys) pmm_free(s->out_phys, PAGE_SIZE);
    if (s->hid_phys) pmm_free(s->hid_phys, PAGE_SIZE);
    if (s->led_phys) pmm_free(s->led_phys, PAGE_SIZE);
    kmemset(s, 0, sizeof(*s));
    return false;
}

static const keycode_t kmap[256] = {
    KEY_UNKNOWN, KEY_UNKNOWN, KEY_UNKNOWN, KEY_UNKNOWN, KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0, KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_SPACE, KEY_MINUS, KEY_EQUAL, KEY_LEFT_BRACKET, KEY_RIGHT_BRACKET, KEY_BACKSLASH, KEY_UNKNOWN, KEY_SEMICOLON, KEY_QUOTE, KEY_BACKTICK, KEY_COMMA, KEY_PERIOD, KEY_SLASH, KEY_CAPSLOCK, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12, KEY_UNKNOWN, KEY_SCROLLLOCK, KEY_UNKNOWN, KEY_INSERT, KEY_HOME, KEY_PAGEUP, KEY_DELETE, KEY_END, KEY_PAGEDOWN, KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP, KEY_NUMLOCK, KEY_KPSLASH, KEY_KPMULT, KEY_KPMINUS, KEY_KPPLUS, KEY_KPENTER, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT
};

static const uint8_t mmap[8] = { MOD_LCTRL, MOD_LSHIFT, MOD_LALT, MOD_LGUI, MOD_RCTRL, MOD_RSHIFT, MOD_RALT, MOD_RGUI };

static uint8_t usb_locks = 0;

/*
 * update_leds - Sends a SET_REPORT request to update the keyboard LED indicators
 */
static void update_leds(xhci_hc_t *hc, xhci_slot_t *s, uint8_t leds) {
    if (!s->led_buf) return;
    s->led_buf[0] = leds;
    usb_setup_t req = { USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE, USB_HID_REQ_SET_REPORT, (0x02 << 8) | 0, s->iface, 1 };
    uint32_t d0, d1;
    kmemcpy(&d0, &req, 4);
    kmemcpy(&d1, (uint8_t *)&req + 4, 4);
    uint32_t trt = 2 << 16;
    enq(&s->ep0, RING_SZ, d0, d1, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | trt);
    enq(&s->ep0, RING_SZ, (uint32_t)s->led_phys, (uint32_t)(s->led_phys >> 32), 1, TRB_TYPE(TRB_DATA));
    enq(&s->ep0, RING_SZ, 0, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | TRB_DIR_IN);
    dbw(hc, s->id, 1);
}

/*
 * usb_kbd_feed - Diffs a boot report against the previous one and turns it into key events
 */
int usb_kbd_feed(uint8_t prev[8], const uint8_t r[8], uint8_t *locks, key_event_t *out, int max) {
    static const keycode_t mods[8] = { KEY_LEFT_CTRL, KEY_LEFT_SHIFT, KEY_LEFT_ALT, KEY_LEFT_GUI,
                                       KEY_RIGHT_CTRL, KEY_RIGHT_SHIFT, KEY_RIGHT_ALT, KEY_RIGHT_GUI };
    int n = 0;

    // Too many keys at once, every slot reads 0x01 (ErrorRollOver). Keep the last real state
    if (r[2] == 0x01) return 0;

    uint8_t nmod = 0, c = r[0] ^ prev[0];
    for (int i = 0; i < 8; i++) if (r[0] & (1 << i)) nmod |= mmap[i];

    for (int i = 0; i < 8 && n < max; i++) {
        if (c & (1 << i)) out[n++] = (key_event_t){ mods[i], (r[0] & (1 << i)) != 0, nmod, *locks };
    }

    // Keys in the old report but not the new one went up
    for (int i = 2; i < 8 && n < max; i++) {
        if (!prev[i] || prev[i] >= 116 || kmap[prev[i]] == KEY_UNKNOWN) continue;
        bool found = false;
        for (int j = 2; j < 8; j++) if (r[j] == prev[i]) found = true;
        if (!found) out[n++] = (key_event_t){ kmap[prev[i]], false, nmod, *locks };
    }

    // And keys in the new report but not the old one went down
    for (int i = 2; i < 8 && n < max; i++) {
        if (!r[i] || r[i] >= 116 || kmap[r[i]] == KEY_UNKNOWN) continue;
        bool found = false;
        for (int j = 2; j < 8; j++) if (prev[j] == r[i]) found = true;
        if (found) continue;

        keycode_t k = kmap[r[i]];
        if (k == KEY_CAPSLOCK) *locks ^= LOCK_CAPS;
        else if (k == KEY_NUMLOCK) *locks ^= LOCK_NUM;
        else if (k == KEY_SCROLLLOCK) *locks ^= LOCK_SCROLL;
        out[n++] = (key_event_t){ k, true, nmod, *locks };
    }

    kmemcpy(prev, r, 8);
    return n;
}

/*
 * handle_hid - Feeds a keyboard's report to the input hub and keeps its LEDs in sync
 */
static void handle_hid(xhci_hc_t *hc, xhci_slot_t *s, const uint8_t *r) {
    key_event_t evs[22];
    int n = usb_kbd_feed(s->prev, r, &usb_locks, evs, 22);
    for (int i = 0; i < n; i++) input_handle_key(evs[i]);

    // HID wants bit 0 = Num, bit 1 = Caps, bit 2 = Scroll
    uint8_t hid_leds = ((usb_locks & LOCK_NUM) ? 1 : 0) | ((usb_locks & LOCK_CAPS) ? 2 : 0) | ((usb_locks & LOCK_SCROLL) ? 4 : 0);
    if (s->cur_leds != hid_leds) {
        s->cur_leds = hid_leds;
        update_leds(hc, s, hid_leds);
    }
}

/*
 * arm_int - Re-arms the interrupt IN endpoint to receive further HID reports
 */
static void arm_int(xhci_hc_t *hc, xhci_slot_t *s) {
    uint32_t len = s->is_hub ? s->ep_mps : 8;
    enq(&s->intr, RING_SZ, (uint32_t)s->hid_phys, (uint32_t)(s->hid_phys >> 32), len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_INTR(0));
    dbw(hc, s->id, s->ep_idx);
}

/*
 * complete - Wake a thread blocked on a completion slot
 */
static void complete(xhci_completion_t *comp, trb_t ev) {
    comp->result = ev;
    comp->done = 1;
    if (comp->waiter) {
        comp->waiter->state = T_READY;
        sched_add(comp->waiter);
        comp->waiter = NULL;
    }
}

/*
 * proc_evts - Process all pending events from the host controller's event ring
 */
static void proc_evts(xhci_hc_t *hc) {
    bool got_any = false;

    for (;;) {
        bool was = spinlock_acquire(&hc->lock);
        trb_t *t = deq(hc);
        if (!t) {
            if (got_any) flush_erdp(hc);
            spinlock_release(&hc->lock, was);
            break;
        }
        trb_t ev = *t;
        got_any = true;
        spinlock_release(&hc->lock, was);

        uint8_t ev_type = GET_TYPE(ev.ctrl);

        if (ev_type == TRB_EV_CMD) {
            complete(&hc->cmd_comp, ev);
        } else if (ev_type == TRB_EV_XFER) {
            uint8_t cc = GET_CC(ev.dw2);
            uint8_t slot_id = GET_SLOT(ev.ctrl);
            uint8_t ev_ep = GET_EP(ev.ctrl);
            bool handled = false;
            if (slot_id < 256) {
                xhci_slot_t *s = &hc->dev_slots[slot_id];
                if (s->active && ev_ep == s->ep_idx) {
                    if (cc != CC_SUCCESS && cc != CC_SHORT_PKT) {
                        // The endpoint is halted, and recovering takes commands we can't wait on in here
                        s->needs_reset = true;
                        s->halt_cc = cc;
                        hc->pending_resets = true;
                    } else if (s->is_hub) {
                        // Hub status change notification
                        if (slot_id < 32)
                            hc->pending_hub_slots |= (1u << slot_id);
                        s->resets = 0;
                        arm_int(hc, s);
                    } else {
                        handle_hid(hc, s, s->hid_buf);
                        s->resets = 0;
                        arm_int(hc, s);
                    }
                    if (hc->worker && worker_idle && hc->worker->state == T_BLOCKED && (hc->pending_hub_slots || hc->pending_resets))
                        sched_add(hc->worker);
                    handled = true;
                }
            }
            // Only the transfer someone is actually waiting on, LED updates complete into the void
            if (!handled && slot_id == hc->xfer_comp.slot && ev_ep == hc->xfer_comp.ep)
                complete(&hc->xfer_comp, ev);
        } else if (ev_type == TRB_EV_PORT) {
            uint8_t port = (ev.dw0 >> 24) & 0xFF;
            if (port > 0 && port <= 32) {
                hc->pending_ports |= (1u << (port - 1));
                if (hc->worker && worker_idle && hc->worker->state == T_BLOCKED)
                    sched_add(hc->worker);
            }
        }
    }

    if (got_any) {
        ow32(hc, XHCI_STS, STS_EINT);
        iw32(hc, IR_IMAN, ir32(hc, IR_IMAN) | IMAN_IP);
    }
}

static void cmd_disable_slot(xhci_hc_t *hc, uint8_t slot_id) {
    prepare_wait(hc, TRB_EV_CMD, 0, 0);
    enq(&hc->cmd, RING_SZ, 0, 0, 0, TRB_TYPE(TRB_DIS_SLOT) | TRB_SLOT(slot_id));
    dbw(hc, 0, 0);
    trb_t ev = wait_ev(hc, TRB_EV_CMD, 500);
    uint8_t cc = GET_CC(ev.dw2);
    if (cc != CC_SUCCESS)
        LOGF("[XHCI] cmd_disable_slot %u failed: cc=%u\n", slot_id, cc);
}

/*
 * route_mask - Covers every tier a route string uses, so routes below it match too
 */
static uint32_t route_mask(uint32_t route) {
    uint32_t m = 0;
    for (int shift = 0; shift < 20 && (route >> shift); shift += 4) m |= 0xFu << shift;
    return m;
}

/*
 * handle_hub_changes - Process status changes on external USB hub downstream ports
 */
static void handle_hub_changes(xhci_hc_t *hc, uint32_t hub_mask) {
    for (uint8_t sid = 1; sid < 32; sid++) {
        if (!(hub_mask & (1u << sid))) continue;
        xhci_slot_t *hs = &hc->dev_slots[sid];
        if (!hs->active || !hs->is_hub) continue;

        for (uint8_t i = 1; i <= hs->hub_num_ports; i++) {
            uint32_t status;
            if (!hub_port_status(hc, hs, i, &status)) continue;
            if (!(status & (1u << 16))) continue; // no C_PORT_CONNECTION, nothing came or went

            if (!(status & 1)) {
                // Device disconnected from hub port, so tear down its slot (and anything behind it)
                uint32_t gone = xhci_route_child(hs->route_string, i);
                for (int j = 1; j < 256; j++) {
                    xhci_slot_t *ds = &hc->dev_slots[j];
                    if (!ds->id || ds->root_hub_port != hs->root_hub_port) continue;
                    if ((ds->route_string & route_mask(gone)) != gone) continue;
                    ds->active = false;
                    cmd_disable_slot(hc, j);
                    hc->dcbaa[j] = 0;
                    if (ds->ep0.phys) pmm_free(ds->ep0.phys, PAGE_SIZE);
                    if (ds->intr.phys) pmm_free(ds->intr.phys, PAGE_SIZE);
                    if (ds->out_phys) pmm_free(ds->out_phys, PAGE_SIZE);
                    if (ds->hid_phys) pmm_free(ds->hid_phys, PAGE_SIZE);
                    if (ds->led_phys) pmm_free(ds->led_phys, PAGE_SIZE);
                    kmemset(ds, 0, sizeof(*ds));
                }
                LOGF("[XHCI] hub slot %u port %u: device disconnected\n", sid, i);
                continue;
            }

            if (hub_attach(hc, hs, i)) {
                uint32_t route = xhci_route_child(hs->route_string, i);
                for (int j = 1; j < 256; j++) {
                    xhci_slot_t *ds = &hc->dev_slots[j];
                    if (ds->active && !ds->is_hub && ds->root_hub_port == hs->root_hub_port && ds->route_string == route)
                        arm_int(hc, ds);
                }
                LOGF("[XHCI] hub slot %u port %u: device enumerated\n", sid, i);
            }
        }
    }
}

/*
 * handle_resets - Recovers interrupt endpoints that halted, then re-arms them
 */
static void handle_resets(xhci_hc_t *hc) {
    for (int j = 1; j < 256; j++) {
        xhci_slot_t *s = &hc->dev_slots[j];
        if (!s->active || !s->needs_reset) continue;
        s->needs_reset = false;

        // A device that keeps failing is most likely being unplugged, the port event will clean it up
        if (++s->resets > 3) {
            LOGF("[XHCI] slot %u: endpoint keeps failing (cc=%u), giving up\n", s->id, s->halt_cc);
            continue;
        }
        if (!recover_ep(hc, s, s->ep_idx, &s->intr)) continue;

        // Reset Endpoint zeroes the controller's data toggle, ENDPOINT_HALT zeroes the device's to match
        // (and un-halts the device's side after a STALL)
        usb_setup_t clr = { USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_ENDPOINT, USB_REQ_CLEAR_FEATURE, 0 /* ENDPOINT_HALT */, s->ep_addr, 0 };
        ctrl_xfer(hc, s, &clr, 0);

        LOGF("[XHCI] slot %u: recovered endpoint %u (cc=%u)\n", s->id, s->ep_idx, s->halt_cc);
        arm_int(hc, s);
    }
}

static void handle_pending_ports(xhci_hc_t *hc, uint32_t ports) {
    for (uint8_t p = 0; p < hc->ports && p < 32; p++) {
        if (!(ports & (1u << p))) continue;

        uint32_t sc = or32(hc, XHCI_PORTSC(p));

        // ack ALL change bits so the controller stops asserting interrupts
        ow32(hc, XHCI_PORTSC(p), (sc & PORT_PRESERVE) | (sc & PORT_RW1C));

        // only react to actual connect/disconnect (CSC)
        if (!(sc & PORT_CSC)) continue;

        if (!(sc & PORT_CCS)) {
            // device disconnected, so tear down the slot
            for (int j = 1; j < 256; j++) {
                xhci_slot_t *s = &hc->dev_slots[j];
                if (s->active && s->root_hub_port == p + 1) {
                    s->active = false;
                    cmd_disable_slot(hc, j);
                    hc->dcbaa[j] = 0;
                    if (s->ep0.phys) pmm_free(s->ep0.phys, PAGE_SIZE);
                    if (s->intr.phys) pmm_free(s->intr.phys, PAGE_SIZE);
                    if (s->out_phys) pmm_free(s->out_phys, PAGE_SIZE);
                    if (s->hid_phys) pmm_free(s->hid_phys, PAGE_SIZE);
                    if (s->led_phys) pmm_free(s->led_phys, PAGE_SIZE);
                    kmemset(s, 0, sizeof(*s));
                }
            }
            LOGF("[XHCI] port %u disconnected\n", p + 1);
            continue;
        }

        LOGF("[XHCI] port %u connected, debouncing\n", p + 1);

        // USB 2.0 spec: debounce for 100ms, verify still connected
        sleep_ms(100);
        sc = or32(hc, XHCI_PORTSC(p));
        if (!(sc & PORT_CCS)) {
            LOGF("[XHCI] port %u bounced away during debounce\n", p + 1);
            continue;
        }

        if (!reset_port(hc, p)) continue;
        sleep_ms(50);

        sc = or32(hc, XHCI_PORTSC(p));
        if (!(sc & PORT_CCS) || !(sc & (1 << 1))) continue;

        uint8_t spd = (sc >> PORT_SPD_SHIFT) & PORT_SPD_MASK;
        if (!spd) spd = SPD_FS;

        if (enum_dev(hc, p, spd, 0, p + 1, 0, 0)) {
            for (int j = 1; j < 256; j++) {
                if (hc->dev_slots[j].active && !hc->dev_slots[j].is_hub && hc->dev_slots[j].root_hub_port == p + 1)
                    arm_int(hc, &hc->dev_slots[j]);
            }
            LOGF("[XHCI] keyboard on port %u is live\n", p + 1);
        }
    }
}

/*
 * any_pending - Check if there are any pending port or hub events that need processing
 */
static bool any_pending(void) {
    for (int i = 0; i < hc_cnt; i++) {
        xhci_hc_t *hc = hcs[i];
        if (hc && (hc->pending_ports || hc->pending_hub_slots || hc->pending_resets)) return true;
    }
    return false;
}

/*
 * xhci_worker - Kernel thread that handles hotplug port events
 */
static void xhci_worker(void *arg) {
    (void)arg;

    for (;;) {
        // Check each controller for pending port/hub events, process them if found
        for (int i = 0; i < hc_cnt; i++) {
            xhci_hc_t *hc = hcs[i];
            if (!hc) continue;

            bool iflag = intr_save();
            uint32_t ports = hc->pending_ports;
            uint32_t hubs = hc->pending_hub_slots;
            bool resets = hc->pending_resets;
            hc->pending_ports = 0;
            hc->pending_hub_slots = 0;
            hc->pending_resets = false;
            intr_restore(iflag);

            if (ports)
                handle_pending_ports(hc, ports);
            if (hubs)
                handle_hub_changes(hc, hubs);
            if (resets)
                handle_resets(hc);
        }

        // go back to sleep until the IRQ fires again
        // efficiency stuff
        bool iflag = intr_save();
        if (!any_pending() && hotplug_thread) {
            worker_idle = true;
            hotplug_thread->state = T_BLOCKED;
            intr_restore(iflag);
            sched_yield();
            worker_idle = false;
        } else {
            intr_restore(iflag); // more work arrived while we were processing, loop again
        }
    }
}

/*
 * xhci_irq_handler - Handles the MSI/IRQ for the xHCI controller, triggering event processing
 */
cpu_context_t *xhci_irq_handler(cpu_context_t *ctx) {
    for (int i = 0; i < hc_cnt; i++) {
        proc_evts(hcs[i]);
    }
    return ctx;
}

/*
 * xhci_init - Discovers and initializes xHCI controllers, starting enumeration for connected devices
 */
bool xhci_init(void) {
    pci_dev_t pcis[16];
    int cnt = pci_find_xhci(pcis, 16);
    if (cnt == 0) return false;

    for (int i = 0; i < cnt; i++) {
        pci_dev_t *pci = &pcis[i];
        pci_enable(pci);

        xhci_hc_t *hc = (xhci_hc_t *)kmalloc(sizeof(xhci_hc_t));
        if (!hc) {
            LOGF("[XHCI] failed to allocate controller state for %02x:%02x.%x\n", pci->bus, pci->dev, pci->func);
            continue;
        }

        uint64_t ms = align_up(pci->bar0_size, PAGE_SIZE);
        if (ms < PAGE_SIZE) ms = PAGE_SIZE;
        if (vmm_alloc(NULL, ms, VM_FLAG_WRITE | VM_FLAG_FOREIGN | VM_FLAG_DEVICE, (void *)pci->bar0_phys, (void **)&hc->cap) != VMM_OK) {
            LOGF("[XHCI] failed to map BAR0 for %02x:%02x.%x\n", pci->bus, pci->dev, pci->func);
            kfree(hc);
            continue;
        }

        hc->op = hc->cap + cr8(hc, XHCI_CAPLEN);
        hc->slots = HCS1_SLOTS(cr32(hc, XHCI_HCSPARAMS1));
        hc->ports = HCS1_PORTS(cr32(hc, XHCI_HCSPARAMS1));
        uint32_t hcc1 = cr32(hc, XHCI_HCCPARAMS1);
        hc->ctx_sz = HCC1_CSZ(hcc1) ? 64 : 32;
        hc->ac64 = (hcc1 & 1) != 0;
        hc->rt = hc->cap + (cr32(hc, XHCI_RTSOFF) & ~0x1F);
        hc->db = (uint32_t *)(hc->cap + (cr32(hc, XHCI_DBOFF) & ~3));
        hc->msi_vec = XHCI_MSI_VEC_BASE + i;

        bios_handoff(hc, pci);
        if (!reset_hc(hc)) {
            LOGF("[XHCI] controller reset failed for %02x:%02x.%x\n", pci->bus, pci->dev, pci->func);
            vmm_free(NULL, hc->cap);
            kfree(hc);
            continue;
        }
        spinlock_init(&hc->lock, "xhci_evts");

        hc->dcbaa = dma_alloc(hc, align_up((hc->slots + 1) * 8, 64), &hc->dcbaa_phys);
        uint32_t scratches = HCS2_SCRATCH(cr32(hc, XHCI_HCSPARAMS2));
        if (scratches) {
            uint64_t spa;
            uint64_t *spa_buf = dma_alloc(hc, scratches * 8, &spa);
            for (uint32_t j = 0; j < scratches; j++) dma_alloc(hc, PAGE_SIZE, &spa_buf[j]);
            hc->dcbaa[0] = spa;
        }

        ow32(hc, XHCI_CONFIG, hc->slots & 0xFF);
        ow64(hc, XHCI_DCBAAP_LO, hc->dcbaa_phys);
        ring_init(hc, &hc->cmd, RING_SZ);
        ow64(hc, XHCI_CRCR_LO, (hc->cmd.phys & ~0x3F) | hc->cmd.cyc);
        evt_init(hc);

        start_hc(hc);
        hc->scratch = dma_alloc(hc, PAGE_SIZE, &hc->scratch_phys);

        for (uint8_t p = 0; p < hc->ports; p++) {
            uint32_t sc = or32(hc, XHCI_PORTSC(p));
            if (!(sc & PORT_CCS)) continue;

            if (!reset_port(hc, p)) continue;
            sleep_ms(50);

            sc = or32(hc, XHCI_PORTSC(p));
            if (!(sc & PORT_CCS)) continue;
            if (!(sc & (1 << 1))) continue;

            uint8_t spd = (sc >> PORT_SPD_SHIFT) & PORT_SPD_MASK;
            if (!spd) spd = SPD_FS;

            enum_dev(hc, p, spd, 0, p + 1, 0, 0);
        }

        irq_register(hc->msi_vec, (irq_handler_t)xhci_irq_handler);
        pci_cfg_msi(pci, hc->msi_vec, lapic_get_id());

        // Author's Note: This is quite critical.
        // Drain any stale events left from enumeration 
        // If IMAN IP is still set the controller won't
        // generate a new MSI for future events, blocking hotplug forever

        proc_evts(hc);
        flush_erdp(hc);
        ow32(hc, XHCI_STS, STS_EINT);
        iw32(hc, IR_IMAN, ir32(hc, IR_IMAN) | IMAN_IE | IMAN_IP);

        for (int j = 0; j < 256; j++) {
            if (hc->dev_slots[j].active && !hc->dev_slots[j].is_hub) arm_int(hc, &hc->dev_slots[j]); // hubs arm themselves
        }

        hcs[hc_cnt++] = hc;
        LOGF("[XHCI] controller %02x:%02x.%x ready (ports=%u slots=%u vec=%u)\n",
             pci->bus, pci->dev, pci->func, hc->ports, hc->slots, hc->msi_vec);
    }

    // return true if any controller came up, a keyboard might be plugged in later
    return hc_cnt > 0;
}

/*
 * xhci_hotplug_init - Starts the hotplug worker thread
 * Author's Note: You can ignore calling this if you don't care about hotplugging
 */
#ifdef GATA_KBD_HOTPLUG
void xhci_hotplug_init(void) {
    if (hc_cnt == 0) {
        LOGF("[XHCI] hotplug init skipped: no active controllers\n");
        return;
    }

    if (!hotplug_tty) {
        hotplug_tty = tty_create();
        if (!hotplug_tty) {
            LOGF("[XHCI] failed to create hidden hotplug TTY\n");
            return;
        }
        hotplug_tty->hidden = true;
    }

    if (!hotplug_proc) {
        hotplug_proc = process_create("xhci_hotplug", hotplug_tty);
        if (!hotplug_proc) {
            LOGF("[XHCI] failed to create shared hotplug process\n");
            return;
        }
    }

    if (!hotplug_thread) {
        hotplug_thread = thread_create(hotplug_proc, "xhci_hotplug", xhci_worker, NULL, false, 0);
        if (!hotplug_thread) {
            LOGF("[XHCI] failed to create shared hotplug thread\n");
            process_destroy(hotplug_proc);
            hotplug_proc = NULL;
            return;
        }

        sched_add(hotplug_thread);
        LOGF("[XHCI] shared hotplug worker launched (PID=%u TID=%u)\n",
             hotplug_proc->pid, hotplug_thread->tid);
    }

    for (int i = 0; i < hc_cnt; i++) {
        xhci_hc_t *hc = hcs[i];
        if (!hc) continue;
        hc->worker = hotplug_thread;
    }
}
#else
void xhci_hotplug_init(void) {
    LOGF("[XHCI] hotplug support not built (GATA_KBD_HOTPLUG not set)\n");
}
#endif // GATA_KBD_HOTPLUG
#endif // GATA_KBD_EXTERNAL || GATA_KBD_HOTPLUG

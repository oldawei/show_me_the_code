#include "riscv.h"
#include "riscv-virt.h"
#include "aplic.h"
#include "imsic.h"
#include "pci.h"
#include "printf/printf.h"

/*
 * PCIe ECAM layout (PCI Express base spec 7.2.2), 1 MiB per bus:
 *   bits 27:20 bus, 19:15 device, 14:12 function, 11:0 register.
 * This is not the legacy CF8/CFC "bus<<16 | dev<<11 | func<<8" layout.
 */
#define PCI_ECAM_OFFSET(bus, dev, func) \
    (((u32)(bus) << 20) | ((u32)(dev) << 15) | ((u32)(func) << 12))

#define PCI_ADDR(addr)  (PCIE0_ECAM + (u32)(addr))
#define PCI_REG8(reg)  (*(volatile u8 *)PCI_ADDR(reg))
#define PCI_REG16(reg)  (*(volatile u16 *)PCI_ADDR(reg))
#define PCI_REG32(reg)  (*(volatile u32 *)PCI_ADDR(reg))

#define PCI_BAR_REG(i)      (PCI_ADDR_BAR0 + 4 * (i))

u8 pci_config_read8(u32 offset)
{
    return PCI_REG8(offset);
}

u16 pci_config_read16(u32 offset)
{
    return PCI_REG16(offset);
}

u32 pci_config_read32(u32 offset)
{
    return PCI_REG32(offset);
}

void pci_config_write8(u32 offset, u8 val)
{
    PCI_REG8(offset) = val;
}

void pci_config_write16(u32 offset, u16 val)
{
    PCI_REG16(offset) = val;
}

void pci_config_write32(u32 offset, u32 val)
{
    PCI_REG32(offset) = val;
}

void pci_config_read(void *buf, u32 len, u32 offset)
{
    volatile u8 *dst = (volatile u8 *)buf;
    while (len) {
        *dst = PCI_REG8(offset);
        --len;
        ++dst;
        ++offset;
    }
}

/*
 * Size a BAR by writing all ones and reading back the address mask.
 * The original value is restored before returning. For a 64-bit memory BAR
 * both the low and the high register have to take part in the sizing.
 */
static u64 pci_bar_probe_size(u32 bar_reg, int is_64)
{
    u32 orig_lo = pci_config_read32(bar_reg);
    u32 orig_hi = is_64 ? pci_config_read32(bar_reg + 4) : 0;

    pci_config_write32(bar_reg, 0xFFFFFFFF);
    if (is_64) {
        pci_config_write32(bar_reg + 4, 0xFFFFFFFF);
    }
    __sync_synchronize();

    u64 mask = pci_config_read32(bar_reg);
    if (is_64) {
        mask |= (u64)pci_config_read32(bar_reg + 4) << 32;
    }
    mask &= ~(u64)0xF;  // low 4 bits are flags

    pci_config_write32(bar_reg, orig_lo);
    if (is_64) {
        pci_config_write32(bar_reg + 4, orig_hi);
    }
    __sync_synchronize();

    if (mask == 0) {
        return 0;       // unimplemented BAR
    }

    return (~mask) + 1;
}

/*
 * Assign memory BARs of one function from the PCIe MMIO window.
 * I/O BARs and unimplemented BARs are left alone; the driver only ever
 * talks to MMIO BARs.
 */
static void pci_setup_bars(u32 pci_base)
{
    u16 cmd = pci_config_read16(pci_base + PCI_ADDR_COMMAND);
    cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    pci_config_write16(pci_base + PCI_ADDR_COMMAND, cmd);

    for (int i = 0; i < 6; ++i) {
        u32 bar_reg = pci_base + PCI_BAR_REG(i);
        u32 bar = pci_config_read32(bar_reg);

        if (bar & PCI_BAR_IS_IO) {
            PLOG("bar%d: i/o bar 0x%08x (skipped)\n", i, bar);
            continue;
        }

        int is_64 = ((bar & 0x6) == PCI_BAR_IS_MEM64);
        if (is_64 && i == 5) {
            printf("bar5: 64-bit BAR has no room for its high half\n");
            continue;
        }
        u64 sz = pci_bar_probe_size(bar_reg, is_64);
        if (sz == 0) {
            PLOG("bar%d: not implemented\n", i);
            continue;
        }
        if (sz < PCI_BAR_MIN_SZ) {
            PLOG("bar%d: size 0x%x below minimum, skipped\n", i, (u32)sz);
            pci_config_write32(bar_reg, 0);
            continue;
        }

        u32 addr = pci_alloc_mmio((u32)sz);
        if (addr == 0) {
            printf("bar%d: mmio window exhausted (size 0x%x)\n", i, (u32)sz);
            break;
        }

        pci_config_write32(bar_reg, addr);
        if (is_64) {
            pci_config_write32(bar_reg + 4, 0);
        }
        __sync_synchronize();

        PLOG("bar%d: 0x%08x -> 0x%08x, size 0x%x%s\n", i, bar, addr, (u32)sz,
                is_64 ? " (64-bit)" : "");

        if (is_64) {
            ++i;    // the next BAR slot is the high half
        }
    }
}

/*
 * Find a PCI function by vendor/device id, map its BARs and return the
 * ECAM offset of that function (0 when not found). The returned value is
 * used by the caller as "pci_base" for all config space accesses.
 */
u32 pci_device_probe(u16 vendor_id, u16 device_id)
{
    u32 pci_id = ((u32)device_id << 16) | vendor_id;

    PLOG("vendor_id: 0x%08x\n", vendor_id);
    PLOG("device_id: 0x%08x\n", device_id);

    for (int bus = 0; bus < 256; bus++) {
        for (int dev = 0; dev < 32; dev++) {
            u32 fn0 = PCI_ECAM_OFFSET(bus, dev, 0);

            // a missing function 0 returns 0xffff on the vendor id
            if (pci_config_read16(fn0) == 0xFFFF) {
                continue;
            }

            u8 hdr = pci_config_read8(fn0 + PCI_ADDR_HEADER_TYPE);
            int nfunc = (hdr & PCI_HEADER_TYPE_MULTI_FUNC) ? 8 : 1;

            for (int func = 0; func < nfunc; ++func) {
                u32 fbase = PCI_ECAM_OFFSET(bus, dev, func);
                if (pci_config_read32(fbase) != pci_id) {
                    continue;
                }

                PLOG("found at bus %d dev %d func %d (ecam 0x%08x)\n",
                        bus, dev, func, fbase);
                pci_setup_bars(fbase);
                PLOG("bar_addr : 0x%08x\n", fbase);
                return fbase;
            }
        }
    }

    return 0;
}

void pci_set_msix(struct pci_msix *msix, u32 pci_base, u32 pos, trap_handler_fn *msix_isr, int isr_cnt)
{
    struct pci_msix_cap cap;
    pci_config_read(&cap, sizeof(cap), pos);

    if (cap.cap_vndr != PCI_CAP_ID_MSIX) {
        printf("pci: cap 0x%02x is not msi-x\n", pos);
        return;
    }

    int msix_bar = (cap.table & MSIX_BAR_MASK);
    int irq_num = (cap.ctrl & MSIX_SIZE_MASK) + 1;
    u32 tbl_off = (cap.table & ~MSIX_BAR_MASK);
    u32 pba_off = (cap.pba & ~MSIX_BAR_MASK);

    if (msix_bar >= 6) {
        printf("pci: msi-x capability points at invalid bar %d\n", msix_bar);
        return;
    }

    u32 bar_val = pci_config_read32(pci_base + PCI_BAR_REG(msix_bar));
    if (bar_val & PCI_BAR_IS_IO) {
        printf("pci: msi-x table is in an i/o bar, unsupported\n");
        return;
    }
    u32 msix_addr = bar_val & 0xFFFFFFF0;
    u32 tbl_addr = msix_addr + tbl_off;
    u32 pba_addr = msix_addr + pba_off;

    // MSI-X is edge triggered: keep the legacy INTx line out of the way
    u16 cmd = pci_config_read16(pci_base + PCI_ADDR_COMMAND);
    cmd |= PCI_COMMAND_INTX_DISABLE;
    pci_config_write16(pci_base + PCI_ADDR_COMMAND, cmd);

    // enable msi-x with the function mask set while the table is programmed
    pci_config_write16(pos + 2, (u16)(cap.ctrl | MSIX_ENABLE_BIT | MSIX_MASK_BIT));
    pci_config_read(&cap, sizeof(cap), pos);

    PLOG("ctrl: 0x%04x\n", cap.ctrl);
    PLOG("table: 0x%08x\n", cap.table);
    PLOG("pba: 0x%08x\n", cap.pba);
    PLOG("irq_num: %d\n", irq_num);
    PLOG("msix_bar: %d\n", msix_bar);
    PLOG("tbl_off: 0x%08x\n", tbl_off);
    PLOG("pba_off: 0x%08x\n", pba_off);
    PLOG("msix_addr: 0x%08x\n", msix_addr);
    PLOG("tbl_addr: 0x%08x\n", tbl_addr);
    PLOG("pba_addr: 0x%08x\n", pba_addr);

    msix->bar_num = msix_bar;
    msix->irq_num = irq_num;
    msix->cap_pos = pos;
    // on a re-arm (after *_close) reuse the irq numbers already assigned to
    // this function instead of consuming new ones
    u32 reuse_base = msix->irq_base;
    msix->irq_used = 0;
    msix->tbl_addr = tbl_addr;
    msix->pba_addr = pba_addr;

    // MMIO: must go through a volatile pointer, the device can change it
    volatile struct pci_msix_tbl *tbl = (volatile struct pci_msix_tbl *)tbl_addr;
    u32 imsic_addr = imsic_get_addr(APLIC_MACHINE, 0);

    for (int i = 0; i < irq_num; ++i) {
        if (i >= isr_cnt || msix_isr[i] == NULL) {
            tbl[i].ctrl = 1;    // vector mask bit: no handler, keep masked
            continue;
        }

        u32 irq = reuse_base ? (reuse_base + (u32)msix->irq_used)
                             : pci_alloc_irq_number();
        if (irq == 0) {
            printf("pci: out of msi-x irq slots, vector %d left masked\n", i);
            tbl[i].ctrl = 1;
            continue;
        }
        if (msix->irq_base == 0) {
            msix->irq_base = irq;
        }
        msix->irq_used += 1;

        tbl[i].addr_l = imsic_addr;
        tbl[i].addr_h = 0;
        tbl[i].msg_data = irq;
        tbl[i].ctrl = 0;
        dsb();

        set_msix_handler(msix_isr[i], irq);
        aplic_enable(irq);
    }

    // unmask the function once all vectors point at valid IMSIC addresses
    pci_config_write16(pos + 2, (u16)((cap.ctrl & ~MSIX_MASK_BIT) | MSIX_ENABLE_BIT));
    dsb();
}

/*
 * Stop delivering this function's MSI-X interrupts and detach the handlers.
 * Called from the virtual *_close() paths, before the device is reset.
 */
void pci_msix_close(struct pci_msix *msix)
{
    if (msix->irq_base == 0) {
        return;
    }

    for (int i = 0; i < msix->irq_used; ++i) {
        int irq = msix->irq_base + i;
        aplic_disable(irq);
        set_ext_handler(NULL, irq);
    }

    // keep irq_base/irq_used: a later pci_set_msix() re-arm reuses them
}

u32 pci_alloc_irq_number(void)
{
    static u32 n_off = 0;

    if (n_off >= PCI_MSIX_MAX_IRQS) {
        return 0;
    }

    u32 irq = APLIC_MSIX0_IRQ + n_off;
    n_off += 1;
    return irq;
}

/*
 * Allocate a naturally aligned slot in the PCIe MMIO window. A memory BAR
 * must be aligned to its own size; the device (and QEMU) masks the low
 * address bits accordingly, so a merely page-aligned BAR would read back
 * with part of its address cleared.
 */
u32 pci_alloc_mmio(u32 sz)
{
    static u32 s_off = 0;

    if (sz == 0 || (sz & (sz - 1)) != 0) {
        return 0;   // zero or non power-of-two size
    }

    u32 start = (s_off + sz - 1) & ~(sz - 1);
    if (start + sz > PCIE0_MMIO_SIZE) {
        printf("pci: mmio window full (used 0x%x, need 0x%x)\n", s_off, sz);
        return 0;
    }

    s_off = start + sz;
    return PCIE0_MMIO + start;
}

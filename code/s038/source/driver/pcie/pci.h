#ifndef PCI_H_
#define PCI_H_

#include "types.h"
#include "riscv32.h"

#define PCI_ADDR_BAR0    		0x10
#define PCI_ADDR_CAP    		0x34
#define PCI_ADDR_COMMAND        0x04
#define PCI_ADDR_HEADER_TYPE    0x0C

/* command register bits */
#define PCI_COMMAND_MEMORY         0x0002
#define PCI_COMMAND_MASTER         0x0004
#define PCI_COMMAND_INTX_DISABLE   0x0400

/* header type bits */
#define PCI_HEADER_TYPE_MULTI_FUNC 0x80

/* BAR bits */
#define PCI_BAR_IS_IO              0x00000001
#define PCI_BAR_IS_MEM64           0x00000004  /* type bits [2:1] == 10b */

#define PCI_CAP_ID_VNDR		    0x09
#define PCI_CAP_ID_MSIX		    0x11

#define PCI_BAR_MIN_SZ          (4*1024)
#define PCI_MSIX_MAX_IRQS       32

/* compile with -DPCI_DEBUG=1 to dump capability/BAR probing details */
#ifndef PCI_DEBUG
#define PCI_DEBUG               0
#endif

#if PCI_DEBUG
#define PLOG(...)               printf(__VA_ARGS__)
#else
#define PLOG(...)               do { } while (0)
#endif

#define PCI_MSIX_ENABLE 0x8000
struct pci_msix_cap {
    u8 cap_vndr; /* Generic PCI field: PCI_CAP_ID_VNDR */
    u8 cap_next; /* Generic PCI field: next ptr. */
#define MSIX_ENABLE_BIT (1 << 15)
#define MSIX_MASK_BIT   (1 << 14)
#define MSIX_SIZE_MASK  (0x7FF)
    u16 ctrl;
#define MSIX_BAR_MASK  (0x07)
    u32 table;
    u32 pba;
};

struct pci_msix {
    int bar_num;
    int irq_num;
    int irq_used;   /* number of vectors actually given an irq */
    u32 irq_base;   /* first irq number handed to this function, 0 if none */
    u32 cap_pos;    /* config-space offset of the MSI-X capability */
    u32 tbl_addr;
    u32 pba_addr;
};

struct pci_msix_tbl {
    u32 addr_l;
    u32 addr_h;
    u32 msg_data;
    u32 ctrl;
};


u8 pci_config_read8(u32 offset);
u16 pci_config_read16(u32 offset);
u32 pci_config_read32(u32 offset);
void pci_config_write8(u32 offset, u8 val);
void pci_config_write16(u32 offset, u16 val);
void pci_config_write32(u32 offset, u32 val);
void pci_config_read(void *buf, u32 len, u32 offset);
u32 pci_device_probe(u16 vendor_id, u16 device_id);
void pci_set_msix(struct pci_msix *msix, u32 pci_base, u32 pos, trap_handler_fn *msix_isr, int isr_cnt);
void pci_msix_close(struct pci_msix *msix);
u32 pci_alloc_irq_number(void);
u32 pci_alloc_mmio(u32 sz);
#endif /* PCI_H_ */

#include <string.h>
#include "riscv.h"
#include "riscv-virt.h"
#include "printf/printf.h"
#include "pci.h"
#include "nvme.h"

#define NVME_MMIO32(off)  (*(volatile u32 *)(g_nvme.bar0 + (off)))
#define NVME_MMIO64(off)  (*(volatile u64 *)(g_nvme.bar0 + (off)))

#define NVME_DEFAULT_TIMEOUT  2000000000ULL
#define NVME_DOORBELL(qid, is_cq) \
    (NVME_REG_DBS + ((2u * (qid) + ((is_cq) ? 1u : 0u)) * g_nvme.doorbell_stride))

struct nvme_dev g_nvme;

/* DMA-visible, page aligned queue and PRP storage */
static u8  gs_asq_mem[4096] __attribute__((aligned(4096)));
static u8  gs_acq_mem[4096] __attribute__((aligned(4096)));
static u8  gs_iosq_mem[4096] __attribute__((aligned(4096)));
static u8  gs_iocq_mem[4096] __attribute__((aligned(4096)));
static u64 gs_prp_list[512] __attribute__((aligned(4096)));
/* One 4 KiB SGL segment page (holds up to 256 16-byte descriptors) */
static u8  gs_sgl_seg[4096] __attribute__((aligned(4096)));

static struct nvme_sqe      *asq(void) { return (struct nvme_sqe *)gs_asq_mem; }
static struct nvme_completion *acq(void) { return (struct nvme_completion *)gs_acq_mem; }
static struct nvme_sqe      *iosq(void) { return (struct nvme_sqe *)gs_iosq_mem; }
static struct nvme_completion *iocq(void) { return (struct nvme_completion *)gs_iocq_mem; }

static u16 nvme_alloc_cid(void)
{
    u16 cid = g_nvme.next_cid++;
    if (g_nvme.next_cid == 0) {
        g_nvme.next_cid = 1;
    }
    if (cid == 0) {
        cid = g_nvme.next_cid++;
    }
    return cid;
}

static void nvme_ring_sq(u16 qid, u16 tail)
{
    dsb();
    NVME_MMIO32(NVME_DOORBELL(qid, 0)) = tail;
    dsb();
}

static void nvme_ring_cq(u16 qid, u16 head)
{
    dsb();
    NVME_MMIO32(NVME_DOORBELL(qid, 1)) = head;
    dsb();
}

static int nvme_wait_csts(u32 want, u64 timeout)
{
    u64 start = rdtime();
    while (1) {
        u32 csts = NVME_MMIO32(NVME_REG_CSTS);
        if ((csts & NVME_CSTS_RDY) == (want ? NVME_CSTS_RDY : 0)) {
            return NVME_OK;
        }
        if (csts & NVME_CSTS_CFS) {
            printf("nvme: controller fatal status\n");
            return NVME_E_ERROR;
        }
        if (rdtime() - start > timeout) {
            printf("nvme: timeout waiting for CSTS.RDY=%u (csts=0x%08x)\n",
                   want, csts);
            return NVME_E_TIMEOUT;
        }
    }
}

static int nvme_find_msix_cap(u32 pci_base, u32 *pos_out)
{
    u32 pos = pci_config_read8(pci_base + PCI_ADDR_CAP);
    int guard = 0;
    while (pos && guard++ < 48) {
        u8 id = pci_config_read8(pci_base + pos);
        if (id == PCI_CAP_ID_MSIX) {
            /* pci_set_msix() expects an ECAM-relative address (pci_base +
             * config offset), the same convention virtio-pci uses. */
            *pos_out = pci_base + pos;
            return 0;
        }
        pos = pci_config_read8(pci_base + pos + 1);
    }
    return -1;
}

static int nvme_msix_setup(void)
{
    u32 pos = 0;
    if (nvme_find_msix_cap(g_nvme.pci_base, &pos) != 0) {
        printf("nvme: no msi-x capability, using polling only\n");
        g_nvme.use_msix = 0;
        g_nvme.msix_active = 0;
        return 0;
    }

    g_nvme.msix_pos = pos;
    if (g_nvme.msix.cap_pos == 0) {
        memset(&g_nvme.msix, 0, sizeof(g_nvme.msix));
    }
    /* Vector 0 = admin queue, vector 1 = I/O queue. pci_set_msix()
     * allocates two consecutive IMSIC irq numbers from APLIC_MSIX0_IRQ. */
    trap_handler_fn isr[2] = { nvme_admin_irq_handler, nvme_io_irq_handler };
    pci_set_msix(&g_nvme.msix, g_nvme.pci_base, pos, isr, 2);
    if (g_nvme.msix.irq_used >= 2) {
        g_nvme.admin_irq_no = g_nvme.msix.irq_base;
        g_nvme.io_irq_no = g_nvme.msix.irq_base + 1;
    } else {
        g_nvme.admin_irq_no = g_nvme.msix.irq_base;
        g_nvme.io_irq_no = 0;
    }
    /* pci_set_msix() allocates irq numbers internally and enables the
     * function; confirm the enable bit stuck. Completions are still reaped
     * by polling, the interrupt handlers only count notifications. */
    u16 ctrl = pci_config_read16(pos + 2);
    g_nvme.use_msix = ((ctrl & MSIX_ENABLE_BIT) && g_nvme.msix.irq_used >= 2)
                      ? 1 : 0;
    g_nvme.msix_active = g_nvme.use_msix;
    return 0;
}

int nvme_irq_handler(int irq)
{
    (void)irq;
    g_nvme.irq_count++;
    return 0;
}

int nvme_admin_irq_handler(int irq)
{
    (void)irq;
    g_nvme.admin_irq_count++;
    g_nvme.irq_count++;
    return 0;
}

int nvme_io_irq_handler(int irq)
{
    (void)irq;
    g_nvme.io_irq_count++;
    g_nvme.irq_count++;
    return 0;
}

int nvme_probe(void)
{
    if (g_nvme.present) {
        return NVME_OK;
    }
    memset(&g_nvme, 0, sizeof(g_nvme));
    g_nvme.doorbell_stride = 4;
    g_nvme.timeout = NVME_DEFAULT_TIMEOUT;

    u32 pci_base = pci_device_probe(NVME_PCI_VENDOR_ID, NVME_PCI_DEVICE_ID);
    if (!pci_base) {
        printf("nvme: device %04x:%04x not found\n",
               NVME_PCI_VENDOR_ID, NVME_PCI_DEVICE_ID);
        return NVME_E_NO_DEV;
    }

    g_nvme.pci_base = pci_base;
    u32 bar0 = pci_config_read32(pci_base + PCI_ADDR_BAR0);
    if (bar0 & PCI_BAR_IS_IO) {
        printf("nvme: BAR0 is an I/O BAR, unsupported\n");
        return NVME_E_ERROR;
    }
    g_nvme.bar0 = bar0 & 0xFFFFFFF0u;
    if ((bar0 & 0x6) == PCI_BAR_IS_MEM64) {
        /* upper 32 bits are zero in our 32-bit MMIO window */
        (void)pci_config_read32(pci_base + PCI_ADDR_BAR0 + 4);
    }
    printf("nvme: pci %04x:%04x at ecam 0x%08x bar0 0x%08x\n",
           NVME_PCI_VENDOR_ID, NVME_PCI_DEVICE_ID,
           pci_base, g_nvme.bar0);

    nvme_msix_setup();
    g_nvme.present = 1;
    return NVME_OK;
}

static void nvme_fill_prp(u64 addr, u32 len, struct nvme_sqe *sqe)
{
    sqe->prp1 = 0;
    sqe->prp2 = 0;
    sqe->flags = (u8)(sqe->flags & ~NVME_SQE_PSDT_MASK);

    u32 pages = (len == 0 || addr == 0) ? 0 : (len + 4095u) / 4096u;
    if (pages == 0) {
        g_nvme.prp_last_prp1 = 0;
        g_nvme.prp_last_prp2 = 0;
        g_nvme.prp_last_len = len;
        g_nvme.prp_last_pages = 0;
        for (int i = 0; i < 8; ++i) {
            g_nvme.prp_last_list[i] = 0;
        }
        return;
    }

    sqe->prp1 = addr;
    if (pages == 2) {
        /* two pages: PRP2 points straight at the second page */
        sqe->prp2 = addr + 4096u;
    } else if (pages > 2) {
        /* more than two pages: PRP2 points at a PRP list page holding the
         * addresses of the remaining pages (list[0] is page 2) */
        for (u32 i = 1; i < pages && i <= 512; ++i) {
            gs_prp_list[i - 1] = addr + ((u64)i * 4096u);
        }
        dsb();
        sqe->prp2 = (u64)(u32)gs_prp_list;
    }

    /* record what was programmed so the self-test can inspect PRP usage */
    g_nvme.prp_last_prp1 = sqe->prp1;
    g_nvme.prp_last_prp2 = sqe->prp2;
    g_nvme.prp_last_len = len;
    g_nvme.prp_last_pages = pages;
    for (u32 i = 0; i < 8; ++i) {
        g_nvme.prp_last_list[i] =
            (pages > 2 && i + 1u < pages) ? gs_prp_list[i] : 0;
    }
}

int nvme_sgl_supported(void)
{
    u32 nvm = g_nvme.sgls & NVME_SGLS_NVM_MASK;
    return nvm == NVME_SGLS_NVM_SUPPORTED ||
           nvm == NVME_SGLS_NVM_DWORD_ALIGNED;
}

u32 nvme_sgl_nvm_mode(void)
{
    return g_nvme.sgls & NVME_SGLS_NVM_MASK;
}

int nvme_sgl_bitbucket_supported(void)
{
    return (g_nvme.sgls & NVME_SGLS_BITBUCKET) != 0;
}

int nvme_sgl_keyed_supported(void)
{
    return (g_nvme.sgls & NVME_SGLS_KEYED_SGL) != 0;
}

const char *nvme_sgl_mode_str(int mode)
{
    switch (mode) {
    case NVME_SGL_OFF: return "prp";
    case NVME_SGL_SINGLE: return "sgl-single";
    case NVME_SGL_SEGMENT: return "sgl-segment";
    default: return "unknown";
    }
}

int nvme_get_sgl_mode(void)
{
    return g_nvme.sgl_mode;
}

int nvme_set_sgl_mode(int mode)
{
    if (mode != NVME_SGL_OFF && mode != NVME_SGL_SINGLE &&
        mode != NVME_SGL_SEGMENT) {
        return NVME_E_BAD_ARG;
    }
    if (mode != NVME_SGL_OFF && !nvme_sgl_supported()) {
        return NVME_E_ERROR;
    }
    g_nvme.sgl_mode = mode;
    return NVME_OK;
}

/*
 * Program the SQE data pointer. SGL is used for I/O commands when the
 * controller advertises SGL support and g_nvme.sgl_mode selects a mode:
 *  - SINGLE:  one Data Block descriptor in SQE SGL1 covering the transfer
 *  - SEGMENT: SQE SGL1 is a Last Segment descriptor pointing at a 4 KiB SGL
 *             segment page with one Data Block descriptor per 4 KiB page
 * The SGL1 descriptor overlaps the 16-byte prp1/prp2 area of the SQE.
 */
static int nvme_fill_sgl(u64 addr, u32 len, struct nvme_sqe *sqe, int mode)
{
    struct nvme_sgl_desc *sgl1 = (struct nvme_sgl_desc *)&sqe->prp1;

    sqe->prp1 = 0;
    sqe->prp2 = 0;
    sqe->flags = (u8)((sqe->flags & ~NVME_SQE_PSDT_MASK) |
                      NVME_SQE_PSDT_SGL);

    if (len == 0 || addr == 0) {
        sgl1->addr = 0;
        sgl1->len = 0;
        sgl1->rsvd[0] = 0; sgl1->rsvd[1] = 0; sgl1->rsvd[2] = 0;
        sgl1->type = NVME_SGL_TYPE_CODE(NVME_SGL_TYPE_DATA_BLOCK);
        g_nvme.sgl_last_addr = 0;
        g_nvme.sgl_last_len = 0;
        g_nvme.sgl_last_descs = 0;
        g_nvme.sgl_last_seg_addr = 0;
        g_nvme.sgl_last_seg_len = 0;
        for (int i = 0; i < 8; ++i) {
            g_nvme.sgl_last_ent_addr[i] = 0;
            g_nvme.sgl_last_ent_len[i] = 0;
        }
        return NVME_OK;
    }

    if (mode == NVME_SGL_SINGLE) {
        sgl1->addr = addr;
        sgl1->len = len;
        sgl1->rsvd[0] = 0; sgl1->rsvd[1] = 0; sgl1->rsvd[2] = 0;
        sgl1->type = NVME_SGL_TYPE_CODE(NVME_SGL_TYPE_DATA_BLOCK);
        g_nvme.sgl_last_addr = addr;
        g_nvme.sgl_last_len = len;
        g_nvme.sgl_last_descs = 1;
        g_nvme.sgl_last_seg_addr = 0;
        g_nvme.sgl_last_seg_len = 0;
        for (int i = 0; i < 8; ++i) {
            g_nvme.sgl_last_ent_addr[i] = (i == 0) ? addr : 0;
            g_nvme.sgl_last_ent_len[i] = (i == 0) ? len : 0;
        }
        return NVME_OK;
    }

    if (mode != NVME_SGL_SEGMENT) {
        return NVME_E_BAD_ARG;
    }

    u32 pages = (len + 4095u) / 4096u;
    if (pages > sizeof(gs_sgl_seg) / sizeof(struct nvme_sgl_desc)) {
        return NVME_E_BAD_ARG;
    }
    volatile struct nvme_sgl_desc *seg =
        (volatile struct nvme_sgl_desc *)gs_sgl_seg;
    for (u32 i = 0; i < pages; ++i) {
        u32 chunk = len - i * 4096u;
        if (chunk > 4096u) {
            chunk = 4096u;
        }
        seg[i].addr = addr + (u64)i * 4096u;
        seg[i].len = chunk;
        seg[i].rsvd[0] = 0; seg[i].rsvd[1] = 0; seg[i].rsvd[2] = 0;
        seg[i].type = NVME_SGL_TYPE_CODE(NVME_SGL_TYPE_DATA_BLOCK);
    }
    dsb();

    sgl1->addr = (u64)(u32)gs_sgl_seg;
    sgl1->len = pages * sizeof(struct nvme_sgl_desc);
    sgl1->rsvd[0] = 0; sgl1->rsvd[1] = 0; sgl1->rsvd[2] = 0;
    sgl1->type = NVME_SGL_TYPE_CODE(NVME_SGL_TYPE_LAST_SEGMENT);

    g_nvme.sgl_last_addr = addr;
    g_nvme.sgl_last_len = len;
    g_nvme.sgl_last_descs = pages;
    g_nvme.sgl_last_seg_addr = (u64)(u32)gs_sgl_seg;
    g_nvme.sgl_last_seg_len = pages * sizeof(struct nvme_sgl_desc);
    for (u32 i = 0; i < 8; ++i) {
        if (i < pages) {
            g_nvme.sgl_last_ent_addr[i] = seg[i].addr;
            g_nvme.sgl_last_ent_len[i] = seg[i].len;
        } else {
            g_nvme.sgl_last_ent_addr[i] = 0;
            g_nvme.sgl_last_ent_len[i] = 0;
        }
    }
    return NVME_OK;
}

/*
 * Fill the data pointer for an I/O command: PRP (default) or SGL when the
 * configured mode asks for it and the controller supports SGL.
 */
static int nvme_fill_io_data(u64 addr, u32 len, struct nvme_sqe *sqe)
{
    if (g_nvme.sgl_mode != NVME_SGL_OFF && nvme_sgl_supported()) {
        int rc = nvme_fill_sgl(addr, len, sqe, g_nvme.sgl_mode);
        g_nvme.last_psdt = (u8)(sqe->flags & NVME_SQE_PSDT_MASK);
        return rc;
    }
    /* PRP1 + a 512-entry PRP list page covers at most 513 pages */
    u32 pages = (len == 0) ? 0 : (len + 4095u) / 4096u;
    if (pages > 513u) {
        return NVME_E_BAD_ARG;
    }
    nvme_fill_prp(addr, len, sqe);
    g_nvme.last_psdt = (u8)(sqe->flags & NVME_SQE_PSDT_MASK);
    return NVME_OK;
}

static int nvme_wait_cqe(volatile struct nvme_completion *cq, u16 *head,
                         u8 *phase, u16 depth, u16 expected_cid,
                         struct nvme_completion *out, u16 cq_id)
{
    u64 start = rdtime();
    while (1) {
        volatile struct nvme_completion *slot = &cq[*head];
        u16 st = slot->status;
        dsb();
        if ((st & 1u) == (u16)(*phase & 1u)) {
            out->result = slot->result;
            out->sq_head = slot->sq_head;
            out->sq_id = slot->sq_id;
            out->cid = slot->cid;
            out->status = st;
            dsb();

            *head = (*head + 1) % depth;
            if (*head == 0) {
                *phase ^= 1u;
            }
            nvme_ring_cq(cq_id, *head);

            if (expected_cid != 0 && out->cid != expected_cid) {
                /* QEMU never reorders admin/io on a single queue, but keep
                 * the check for hardware that could return another cid */
                printf("nvme: unexpected cid %u (want %u)\n",
                       out->cid, expected_cid);
            }
            if ((out->status >> 1) != 0) {
                g_nvme.last_status = out->status;
                return NVME_E_STATUS;
            }
            return NVME_OK;
        }
        if (rdtime() - start > g_nvme.timeout) {
            printf("nvme: completion timeout (cq head %u phase %u)\n",
                   *head, *phase);
            return NVME_E_TIMEOUT;
        }
    }
}

static int nvme_admin_submit(struct nvme_sqe *cmd, u32 *result)
{
    if (!g_nvme.present) {
        return NVME_E_NO_DEV;
    }
    u16 cid = nvme_alloc_cid();
    cmd->cid = cid;

    struct nvme_sqe *slot = &asq()[g_nvme.asq_tail];
    *slot = *cmd;
    dsb();

    g_nvme.asq_tail = (g_nvme.asq_tail + 1) % NVME_QUEUE_DEPTH;
    nvme_ring_sq(0, g_nvme.asq_tail);

    struct nvme_completion cqe;
    memset(&cqe, 0, sizeof(cqe));
    int rc = nvme_wait_cqe(acq(), &g_nvme.acq_head, &g_nvme.acq_phase,
                           NVME_QUEUE_DEPTH, cid, &cqe, 0);
    if (rc == NVME_OK && result) {
        *result = cqe.result;
    }
    return rc;
}

static int nvme_io_submit(struct nvme_sqe *cmd, u32 *result)
{
    if (!g_nvme.io_ready) {
        return NVME_E_NOT_RDY;
    }
    u16 cid = nvme_alloc_cid();
    cmd->cid = cid;

    struct nvme_sqe *slot = &iosq()[g_nvme.iosq_tail];
    *slot = *cmd;
    dsb();

    g_nvme.iosq_tail = (g_nvme.iosq_tail + 1) % NVME_IO_QUEUE_DEPTH;
    nvme_ring_sq(g_nvme.iosq_id, g_nvme.iosq_tail);

    struct nvme_completion cqe;
    memset(&cqe, 0, sizeof(cqe));
    int rc = nvme_wait_cqe(iocq(), &g_nvme.iocq_head, &g_nvme.iocq_phase,
                           NVME_IO_QUEUE_DEPTH, cid, &cqe, g_nvme.iocq_id);
    if (rc == NVME_OK && result) {
        *result = cqe.result;
    }
    return rc;
}

static int nvme_create_io_queues(void)
{
    struct nvme_sqe sqe;

    /* Create I/O completion queue 1.
     * With MSI-X, IV=1 binds the I/O CQ to MSI-X vector 1 (vector 0 is the
     * admin queue). Without MSI-X (pin/MSI path), IV must be 0. */
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_ADM_CREATE_CQ;
    sqe.prp1 = (u64)(u32)gs_iocq_mem;
    sqe.cdw10 = ((u32)(NVME_IO_QUEUE_DEPTH - 1) << 16) | 1u;
    /* PC=1, IEN=1, IV=(use_msix ? 1 : 0) */
    u32 iv = g_nvme.use_msix ? 1u : 0u;
    sqe.cdw11 = (1u << 0) | (1u << 1) | (iv << 16);
    int rc = nvme_admin_submit(&sqe, NULL);
    if (rc) {
        printf("nvme: create io cq failed: %d (status 0x%04x)\n",
               rc, g_nvme.last_status);
        return rc;
    }

    /* Create I/O submission queue 1 */
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_ADM_CREATE_SQ;
    sqe.prp1 = (u64)(u32)gs_iosq_mem;
    sqe.cdw10 = ((u32)(NVME_IO_QUEUE_DEPTH - 1) << 16) | 1u;
    /* PC=1, QPRIO=0, CQID=1 */
    sqe.cdw11 = (1u << 0) | (1u << 16);
    rc = nvme_admin_submit(&sqe, NULL);
    if (rc) {
        printf("nvme: create io sq failed: %d (status 0x%04x)\n",
               rc, g_nvme.last_status);
        return rc;
    }

    g_nvme.iosq_id = 1;
    g_nvme.iocq_id = 1;
    g_nvme.iosq_tail = 0;
    g_nvme.iocq_head = 0;
    g_nvme.iocq_phase = 1;
    g_nvme.io_ready = 1;
    return NVME_OK;
}

static void nvme_cache_ctrl(const struct nvme_id_ctrl *id)
{
    g_nvme.vid = id->vid;
    g_nvme.ssvid = id->ssvid;
    memcpy(g_nvme.sn, id->sn, 20);
    g_nvme.sn[20] = 0;
    memcpy(g_nvme.mn, id->mn, 40);
    g_nvme.mn[40] = 0;
    memcpy(g_nvme.fr, id->fr, 8);
    g_nvme.fr[8] = 0;
    g_nvme.ver = id->ver;
    g_nvme.nn = id->nn;
    g_nvme.mdts = id->mdts;
    g_nvme.sqes = id->sqes;
    g_nvme.cqes = id->cqes;
    g_nvme.oncs = id->oncs;
    g_nvme.fuses = id->fuses;
    g_nvme.vwc = id->vwc;
    g_nvme.awun = id->awun;
    g_nvme.awupf = id->awupf;
    g_nvme.maxcmd = id->maxcmd;
    g_nvme.oacs = id->oacs;
    g_nvme.lpa = id->lpa;
    g_nvme.elpe = id->elpe;
    g_nvme.frmw = id->frmw;
    g_nvme.fna = id->fna;
    g_nvme.sgls = id->sgls;
}

static u32 nvme_lbads_to_size(u8 lbads)
{
    if (lbads < 9 || lbads > 12) {
        return 0;       /* only 512/1K/2K/4K LBA sizes are supported */
    }
    return 1u << lbads;
}

static void nvme_cache_ns(const struct nvme_id_ns *id)
{
    g_nvme.nsze = id->nsze;
    g_nvme.ncap = id->ncap;
    g_nvme.nuse = id->nuse;
    g_nvme.nlbaf = id->nlbaf;
    g_nvme.flbas = id->flbas;
    g_nvme.lbaf_idx = id->flbas & 0x0f;
    if (g_nvme.lbaf_idx > id->nlbaf || g_nvme.lbaf_idx >= 16) {
        g_nvme.lbaf_idx = 0;
    }
    g_nvme.lbads = id->lbaf[g_nvme.lbaf_idx].lbads;
    g_nvme.lba_size = nvme_lbads_to_size(g_nvme.lbads);
    if (g_nvme.lba_size == 0) {
        printf("nvme: unsupported active lbads %u, falling back to 512\n",
               g_nvme.lbads);
        g_nvme.lbads = 9;
        g_nvme.lba_size = 512;
    }
    /* record which LBA formats we can use (512 and 4096) */
    g_nvme.lbaf_cap = 0;
    for (u32 i = 0; i <= id->nlbaf && i < 16; ++i) {
        u32 sz = nvme_lbads_to_size(id->lbaf[i].lbads);
        if (sz == 512) {
            g_nvme.lbaf_cap |= 1u << 0;
        } else if (sz == 4096) {
            g_nvme.lbaf_cap |= 1u << 1;
        }
    }
}

u32 nvme_lba_size(void)
{
    return g_nvme.lba_size;
}

/*
 * MDTS is in units of the minimum memory page size (CAP.MPSMIN) and is a
 * power of two: max transfer = 2^MDTS * (4096 << MPSMIN). MDTS == 0 means
 * no limit. Our driver only programs MPS(MPSMIN)=0 (4 KiB pages) but the
 * CAP field is used here so the value is right on any controller.
 */
u32 nvme_mdts_bytes(void)
{
    if (g_nvme.mdts == 0) {
        return 0;       /* no limit */
    }
    u32 mpsmin = (g_nvme.cap_hi >> 16) & 0xfu;
    if (mpsmin > 10) {
        mpsmin = 0;     /* sanity clamp: page size 4 KiB << mpsmin */
    }
    u64 page = 4096ULL << mpsmin;
    u64 val = (1ULL << g_nvme.mdts) * page;
    if (val == 0 || val > 0xffffffffULL) {
        return 0xffffffffu;
    }
    return (u32)val;
}

int nvme_mdts_fits(u32 len)
{
    u32 max_xfer = nvme_mdts_bytes();
    if (max_xfer == 0) {
        return 1;
    }
    return len <= max_xfer;
}

/*
 * Return the LBA format index whose lbads gives the requested block size,
 * or -1 if the namespace does not offer it. Reads the namespace identify
 * fresh so it works after a Format NVM.
 */
int nvme_lbaf_for_size(u32 bytes)
{
    static struct nvme_id_ns ns __attribute__((aligned(4096)));
    if (nvme_identify_ns(1, &ns) != NVME_OK) {
        return -1;
    }
    for (u32 i = 0; i <= ns.nlbaf && i < 16; ++i) {
        if ((1u << ns.lbaf[i].lbads) == bytes) {
            return (int)i;
        }
    }
    return -1;
}

int nvme_init(void)
{
    int rc;

    if (!g_nvme.present) {
        rc = nvme_probe();
        if (rc) {
            return rc;
        }
    } else if (g_nvme.msix_pos && !g_nvme.msix_active) {
        /* re-arm msi-x after a previous nvme_shutdown() */
        nvme_msix_setup();
    }

    /* a clean state for the queues: phase tag starts at 1 on a fresh CQ */
    memset(gs_asq_mem, 0, sizeof(gs_asq_mem));
    memset(gs_acq_mem, 0, sizeof(gs_acq_mem));
    memset(gs_iosq_mem, 0, sizeof(gs_iosq_mem));
    memset(gs_iocq_mem, 0, sizeof(gs_iocq_mem));

    g_nvme.asq_tail = 0;
    g_nvme.acq_head = 0;
    g_nvme.acq_phase = 1;
    g_nvme.iosq_tail = 0;
    g_nvme.iocq_head = 0;
    g_nvme.iocq_phase = 1;
    g_nvme.next_cid = 1;
    g_nvme.io_ready = 0;
    g_nvme.present = 1;

    /* Disable the controller before reading CAP/programming queues */
    NVME_MMIO32(NVME_REG_CC) = 0;
    dsb();
    rc = nvme_wait_csts(0, g_nvme.timeout);
    if (rc) {
        return rc;
    }

    g_nvme.cap_lo = NVME_MMIO32(NVME_REG_CAP);
    g_nvme.cap_hi = NVME_MMIO32(NVME_REG_CAP + 4);
    g_nvme.vs = NVME_MMIO32(NVME_REG_VS);
    u32 dstrd = (g_nvme.cap_hi >> 0) & 0x0f;
    g_nvme.doorbell_stride = 4u << dstrd;

    printf("nvme: cap 0x%08x%08x vs 0x%08x dstrd %u\n",
           g_nvme.cap_hi, g_nvme.cap_lo, g_nvme.vs, dstrd);

    /* Validate controller capabilities (NVMe 1.4c CAP) */
    u32 mpsmin = (g_nvme.cap_hi >> 16) & 0xfu;
    if (mpsmin != 0) {
        printf("nvme: CAP.MPSMIN=%u (page %u bytes) unsupported, "
               "driver uses 4 KiB pages\n", mpsmin, 4096u << mpsmin);
        return NVME_E_ERROR;
    }
    u32 mqes = g_nvme.cap_lo & 0xffffu;
    if (mqes + 1u < NVME_QUEUE_DEPTH || mqes + 1u < NVME_IO_QUEUE_DEPTH) {
        printf("nvme: CAP.MQES=%u too small (need %u entries)\n",
               mqes + 1u, NVME_QUEUE_DEPTH);
        return NVME_E_ERROR;
    }
    /* CAP.CSS bit 37 = NVM command set supported */
    if (!(g_nvme.cap_hi & (1u << 5))) {
        printf("nvme: CAP.CSS=0x%02x does not advertise the NVM command set\n",
               (g_nvme.cap_hi >> 5) & 0xffu);
        return NVME_E_ERROR;
    }

    /* program admin queue attributes and base addresses */
    u32 aqa = ((u32)(NVME_QUEUE_DEPTH - 1) << 16) |
              (u32)(NVME_QUEUE_DEPTH - 1);
    NVME_MMIO32(NVME_REG_AQA) = aqa;
    NVME_MMIO32(NVME_REG_ASQ) = (u32)gs_asq_mem;
    NVME_MMIO32(NVME_REG_ASQ + 4) = 0;
    NVME_MMIO32(NVME_REG_ACQ) = (u32)gs_acq_mem;
    NVME_MMIO32(NVME_REG_ACQ + 4) = 0;
    dsb();

    u32 cc = NVME_CC_EN | NVME_CC_CSS_NVM | NVME_CC_MPS_4K |
             NVME_CC_AMS_RR | NVME_CC_IOSQES_64 | NVME_CC_IOCQES_16;
    NVME_MMIO32(NVME_REG_CC) = cc;
    dsb();
    rc = nvme_wait_csts(1, g_nvme.timeout);
    if (rc) {
        return rc;
    }
    if (NVME_MMIO32(NVME_REG_CSTS) & NVME_CSTS_CFS) {
        printf("nvme: controller fatal status (CSTS.CFS) after enable\n");
        return NVME_E_ERROR;
    }

    /*
     * Do not touch INTMS/INTMC here: NVMe 1.4c section 3.1.3/3.1.4 forbids
     * host accesses to these registers when MSI-X is enabled (undefined).
     * Interrupt masks are controlled through the MSI-X table instead.
     */

    /* use a dedicated local buffer for identify, queues are already zeroed */
    static struct nvme_id_ctrl id_ctrl_buf __attribute__((aligned(4096)));
    memset(&id_ctrl_buf, 0, sizeof(id_ctrl_buf));
    rc = nvme_identify_ctrl(&id_ctrl_buf);
    if (rc) {
        printf("nvme: identify controller failed: %d (status 0x%04x)\n",
               rc, g_nvme.last_status);
        return rc;
    }
    nvme_cache_ctrl(&id_ctrl_buf);

    printf("nvme: %04x:%04x model \"%s\" serial \"%s\" fw \"%s\"\n",
           g_nvme.vid, g_nvme.ssvid, g_nvme.mn, g_nvme.sn, g_nvme.fr);

    static struct nvme_id_ns id_ns_buf __attribute__((aligned(4096)));
    memset(&id_ns_buf, 0, sizeof(id_ns_buf));
    rc = nvme_identify_ns(1, &id_ns_buf);
    if (rc) {
        printf("nvme: identify namespace 1 failed: %d (status 0x%04x)\n",
               rc, g_nvme.last_status);
        return rc;
    }
    nvme_cache_ns(&id_ns_buf);
    g_nvme.nvmcap_lo = 0;
    g_nvme.nvmcap_hi = 0;
    printf("nvme: ns1 size %llu blocks, lba %u bytes\n",
           (u64)g_nvme.nsze, g_nvme.lba_size);

    rc = nvme_create_io_queues();
    if (rc) {
        return rc;
    }

    printf("nvme: controller ready\n");
    return NVME_OK;
}

void nvme_shutdown(void)
{
    if (!g_nvme.present) {
        return;
    }
    if (g_nvme.io_ready) {
        /* best effort flush before shutdown */
        (void)nvme_flush(1);
    }

    /* normal shutdown notification, then disable */
    u32 cc = NVME_MMIO32(NVME_REG_CC);
    NVME_MMIO32(NVME_REG_CC) = (cc & ~0x0000c000u) | NVME_CC_SHN_NORMAL;
    dsb();
    u64 start = rdtime();
    while ((NVME_MMIO32(NVME_REG_CSTS) & NVME_CSTS_SHST_MASK) !=
           (2u << 2)) {
        if (rdtime() - start > g_nvme.timeout) {
            break;
        }
    }
    NVME_MMIO32(NVME_REG_CC) = 0;
    dsb();
    (void)nvme_wait_csts(0, g_nvme.timeout);

    if (g_nvme.msix_pos) {
        pci_msix_close(&g_nvme.msix);
        g_nvme.msix_active = 0;
        g_nvme.use_msix = 0;
    }
    g_nvme.io_ready = 0;
}

int nvme_is_ready(void)
{
    return g_nvme.io_ready;
}

int nvme_identify(u8 cns, u32 nsid, void *buf)
{
    if (buf == NULL || ((u32)buf & 0xfff) != 0) {
        return NVME_E_BAD_ARG;
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_ADM_IDENTIFY;
    sqe.nsid = nsid;
    sqe.cdw10 = (u32)cns;
    nvme_fill_prp((u64)(u32)buf, 4096, &sqe);
    return nvme_admin_submit(&sqe, NULL);
}

int nvme_identify_ctrl(struct nvme_id_ctrl *id)
{
    return nvme_identify(NVME_ID_CNS_CTRL, 0, id);
}

int nvme_identify_ns(u32 nsid, struct nvme_id_ns *id)
{
    return nvme_identify(NVME_ID_CNS_NS, nsid, id);
}

int nvme_get_log_page(u32 nsid, u32 log_id, u32 numd, void *buf)
{
    if (buf == NULL || ((u32)buf & 0xfff) != 0) {
        return NVME_E_BAD_ARG;
    }
    if (!(g_nvme.lpa & NVME_LPA_EXTENDED_DATA) && numd > 0xfffu) {
        return NVME_E_BAD_ARG;  /* NUMDL bits 27:16 only without extended data */
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_ADM_GET_LOG_PAGE;
    sqe.nsid = nsid;
    sqe.cdw10 = (log_id & 0xffu) | ((numd & 0xffffu) << 16);
    sqe.cdw11 = (numd >> 16) & 0xffffu;
    nvme_fill_prp((u64)(u32)buf, (numd + 1u) * 4u, &sqe);
    return nvme_admin_submit(&sqe, NULL);
}

int nvme_get_features(u32 fid, u32 sel, u32 *out)
{
    if (sel > 3) {
        return NVME_E_BAD_ARG;      /* NVMe 1.4c: 100b..111b reserved */
    }
    if (sel != 0 && !(g_nvme.oncs & NVME_ONCS_SAVE_SELECT)) {
        return NVME_E_BAD_ARG;      /* ONCS bit4 says non-zero SEL unsupported */
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_ADM_GET_FEATURES;
    sqe.cdw10 = (fid & 0xffu) | ((sel & 0x7u) << 8);
    return nvme_admin_submit(&sqe, out);
}

int nvme_set_features(u32 fid, u32 cdw11, u32 *out)
{
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_ADM_SET_FEATURES;
    sqe.cdw10 = fid & 0xffu;
    sqe.cdw11 = cdw11;
    return nvme_admin_submit(&sqe, out);
}

/*
 * Format NVM (admin opcode 0x80). lbaf selects the LBA format index,
 * mset the metadata setting, pi protection information and ses secure
 * erase setting (CDW10). On success the namespace identify cache is
 * refreshed so nvme_read/write use the new LBA size immediately.
 */
int nvme_format_nvm(u32 nsid, u32 lbaf, u32 mset, u32 pi, u32 ses)
{
    if (!(g_nvme.oacs & NVME_OACS_FORMAT_NVM)) {
        return NVME_E_ERROR;        /* OACS bit1: Format NVM unsupported */
    }
    if (lbaf > g_nvme.nlbaf) {
        return NVME_E_BAD_ARG;      /* invalid LBA format index */
    }
    if (mset > 1) {
        return NVME_E_BAD_ARG;      /* MSET is a single bit (Figure 332) */
    }
    if (pi > 3) {
        return NVME_E_BAD_ARG;      /* PI 4..7 reserved */
    }
    if (ses > 2) {
        return NVME_E_BAD_ARG;      /* SES 3..7 reserved in NVMe 1.4c */
    }
    if (ses == 2 && !nvme_crypto_erase_supported()) {
        return NVME_E_ERROR;        /* crypto erase needs FNA bit2 */
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_ADM_FORMAT_NVM;
    sqe.nsid = nsid;
    sqe.cdw10 = (lbaf & 0xfu) |
                ((mset & 0x1u) << NVME_FMT_FLBAS_MSET_SHIFT) |
                ((pi & 0x7u) << NVME_FMT_PI_SHIFT) |
                ((ses & 0x7u) << NVME_FMT_SES_SHIFT);
    int rc = nvme_admin_submit(&sqe, NULL);
    if (rc) {
        return rc;
    }
    static struct nvme_id_ns id_ns __attribute__((aligned(4096)));
    memset(&id_ns, 0, sizeof(id_ns));
    if (nvme_identify_ns(nsid, &id_ns) == NVME_OK) {
        nvme_cache_ns(&id_ns);
    }
    return NVME_OK;
}

int nvme_admin_passthrough(const struct nvme_sqe *cmd, void *data,
                           u32 data_len, u32 *result)
{
    if (cmd == NULL) {
        return NVME_E_BAD_ARG;
    }
    struct nvme_sqe sqe = *cmd;
    if (data && data_len) {
        if (((u32)data & 0xfff) != 0) {
            return NVME_E_BAD_ARG;
        }
        if (!nvme_mdts_fits(data_len)) {
            return NVME_E_BAD_ARG;
        }
        nvme_fill_prp((u64)(u32)data, data_len, &sqe);
    }
    return nvme_admin_submit(&sqe, result);
}

int nvme_read(u32 nsid, u64 lba, u32 nlb, void *buf)
{
    if (buf == NULL || nlb == 0 || nlb > 0x10000u ||
        ((u32)buf & 0xfff) != 0) {
        return NVME_E_BAD_ARG;
    }
    if (g_nvme.lba_size == 0) {
        return NVME_E_NOT_RDY;
    }
    u64 len64 = (u64)nlb * g_nvme.lba_size;
    if (len64 > 0xffffffffu) {
        return NVME_E_BAD_ARG;
    }
    u32 len = (u32)len64;
    if (lba + nlb > g_nvme.nsze) {
        return NVME_E_BAD_ARG;
    }
    if (!nvme_mdts_fits(len)) {
        return NVME_E_BAD_ARG;
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_IO_READ;
    sqe.nsid = nsid;
    sqe.cdw10 = (u32)(lba & 0xffffffffu);
    sqe.cdw11 = (u32)(lba >> 32);
    sqe.cdw12 = (nlb - 1u) & 0xffffu;
    if (nvme_fill_io_data((u64)(u32)buf, len, &sqe)) {
        return NVME_E_BAD_ARG;
    }
    return nvme_io_submit(&sqe, NULL);
}

int nvme_write(u32 nsid, u64 lba, u32 nlb, const void *buf)
{
    if (buf == NULL || nlb == 0 || nlb > 0x10000u ||
        ((u32)buf & 0xfff) != 0) {
        return NVME_E_BAD_ARG;
    }
    if (g_nvme.lba_size == 0) {
        return NVME_E_NOT_RDY;
    }
    u64 len64 = (u64)nlb * g_nvme.lba_size;
    if (len64 > 0xffffffffu) {
        return NVME_E_BAD_ARG;
    }
    u32 len = (u32)len64;
    if (lba + nlb > g_nvme.nsze) {
        return NVME_E_BAD_ARG;
    }
    if (!nvme_mdts_fits(len)) {
        return NVME_E_BAD_ARG;
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_IO_WRITE;
    sqe.nsid = nsid;
    sqe.cdw10 = (u32)(lba & 0xffffffffu);
    sqe.cdw11 = (u32)(lba >> 32);
    sqe.cdw12 = (nlb - 1u) & 0xffffu;
    if (nvme_fill_io_data((u64)(u32)buf, len, &sqe)) {
        return NVME_E_BAD_ARG;
    }
    return nvme_io_submit(&sqe, NULL);
}

int nvme_flush(u32 nsid)
{
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_IO_FLUSH;
    sqe.nsid = nsid;
    return nvme_io_submit(&sqe, NULL);
}

int nvme_write_zeroes_supported(void)
{
    return (g_nvme.oncs & NVME_ONCS_WRITE_ZEROES) != 0;
}

int nvme_dsm_supported(void)
{
    return (g_nvme.oncs & NVME_ONCS_DSM) != 0;
}

int nvme_write_cache_present(void)
{
    return (g_nvme.vwc & NVME_VWC_PRESENT) != 0;
}

int nvme_crypto_erase_supported(void)
{
    return (g_nvme.fna & NVME_FNA_CRYPTO_ERASE) != 0;
}

/*
 * Write Zeroes (NVM opcode 0x08): write NLB logical blocks of zeros.
 * CDW12: NLB is 0-based in bits 15:0; DEAC (bits 26:25) = 1 requests
 * deallocation of the written blocks. No data buffer is transferred.
 */
int nvme_write_zeroes(u32 nsid, u64 lba, u32 nlb, int deac)
{
    if (g_nvme.lba_size == 0) {
        return NVME_E_NOT_RDY;
    }
    if (nlb == 0 || nlb > 0x10000u) {
        return NVME_E_BAD_ARG;
    }
    if (lba + nlb > g_nvme.nsze) {
        return NVME_E_BAD_ARG;
    }
    if (!nvme_write_zeroes_supported()) {
        return NVME_E_ERROR;
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_IO_WRITE_ZEROES;
    sqe.nsid = nsid;
    sqe.cdw10 = (u32)(lba & 0xffffffffu);
    sqe.cdw11 = (u32)(lba >> 32);
    sqe.cdw12 = ((nlb - 1u) & 0xffffu) |
                (deac ? (1u << NVME_WZ_DEAC_SHIFT) : 0);
    return nvme_io_submit(&sqe, NULL);
}

/*
 * Dataset Management (NVM opcode 0x09): send an array of LBA ranges via
 * the data buffer. CDW10[7:0] holds the number of ranges minus one;
 * CDW11 carries the attribute bits (IDR/IDW/AD). deallocate sets AD.
 * The caller's range buffer must be 4 KiB-page aligned (DMA requirement).
 */
int nvme_dataset_mgmt(u32 nsid, const struct nvme_dsm_range *ranges,
                      u32 nranges, int deallocate, int idr, int idw, int ad)
{
    if (g_nvme.lba_size == 0) {
        return NVME_E_NOT_RDY;
    }
    if (ranges == NULL || nranges == 0 || nranges > 256) {
        return NVME_E_BAD_ARG;
    }
    if (((u32)ranges & 0xfff) != 0) {
        return NVME_E_BAD_ARG;
    }
    if (!nvme_dsm_supported()) {
        return NVME_E_ERROR;
    }
    for (u32 i = 0; i < nranges; ++i) {
        u64 slba = ranges[i].slba;
        u32 len = ranges[i].nlb;    /* 1-based length per NVMe 1.4c */
        if (len == 0 || slba + len > g_nvme.nsze) {
            return NVME_E_BAD_ARG;
        }
    }
    u32 bytes = nranges * sizeof(struct nvme_dsm_range);
    if (!nvme_mdts_fits(bytes)) {
        return NVME_E_BAD_ARG;
    }

    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_IO_DATASET_MGMT;
    sqe.nsid = nsid;
    sqe.cdw10 = (nranges - 1u) & 0xffu;
    sqe.cdw11 = (idr ? NVME_DSM_IDR : 0) |
                (idw ? NVME_DSM_IDW : 0) |
                (deallocate || ad ? NVME_DSM_AD : 0);
    if (nvme_fill_io_data((u64)(u32)ranges, bytes, &sqe)) {
        return NVME_E_BAD_ARG;
    }
    return nvme_io_submit(&sqe, NULL);
}

int nvme_deallocate(u32 nsid, u64 lba, u32 nlb)
{
    static struct nvme_dsm_range range __attribute__((aligned(4096)));
    if (nlb == 0 || nlb > 0x10000u) {
        return NVME_E_BAD_ARG;
    }
    range.context_attrs = 0;
    range.nlb = nlb;            /* 1-based length per NVMe 1.4c */
    range.slba = lba;
    dsb();
    return nvme_dataset_mgmt(nsid, &range, 1, 1, 0, 0, 0);
}

int nvme_io_passthrough(u32 nsid, u8 opcode, u64 lba, u16 nlb,
                        void *data, u32 data_len, u32 *result)
{
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = opcode;
    sqe.nsid = nsid;
    sqe.cdw10 = (u32)(lba & 0xffffffffu);
    sqe.cdw11 = (u32)(lba >> 32);
    sqe.cdw12 = nlb ? ((u32)(nlb - 1u) & 0xffffu) : 0;
    if (data && data_len) {
        if (((u32)data & 0xfff) != 0) {
            return NVME_E_BAD_ARG;
        }
        if (!nvme_mdts_fits(data_len)) {
            return NVME_E_BAD_ARG;
        }
        if (nvme_fill_io_data((u64)(u32)data, data_len, &sqe)) {
            return NVME_E_BAD_ARG;
        }
    }
    return nvme_io_submit(&sqe, result);
}

const char *nvme_status_str(u16 status)
{
    u8 sc = NVME_SC(status);
    u8 sct = NVME_SCT(status);
    if ((status >> 1) == 0) {
        return "SUCCESS";       /* status field (bits 15:1) zero */
    }
    if (sct == 0) {
        /* Generic Command Status (NVMe 1.4c Figures 128/129) */
        switch (sc) {
        case 0x00: return "SUCCESS";
        case 0x01: return "INVALID_OPCODE";
        case 0x02: return "INVALID_FIELD";
        case 0x03: return "COMMAND_ID_CONFLICT";
        case 0x04: return "DATA_TRANSFER_ERROR";
        case 0x05: return "ABORTED_POWER_LOSS";
        case 0x06: return "INTERNAL_ERROR";
        case 0x07: return "ABORTED_BY_REQUEST";
        case 0x08: return "ABORTED_SQ_DELETION";
        case 0x09: return "ABORTED_FAILED_FUSED";
        case 0x0a: return "ABORTED_MISSING_FUSED";
        case 0x0b: return "INVALID_NAMESPACE_OR_FORMAT";
        case 0x0c: return "COMMAND_SEQUENCE_ERROR";
        case 0x0d: return "INVALID_SGL_SEGMENT";
        case 0x0e: return "INVALID_NUM_SGL";
        case 0x0f: return "DATA_SGL_LENGTH_INVALID";
        case 0x10: return "METADATA_SGL_LENGTH_INVALID";
        case 0x11: return "SGL_TYPE_INVALID";
        case 0x12: return "INVALID_USE_OF_CMB";
        case 0x13: return "PRP_OFFSET_INVALID";
        case 0x14: return "ATOMIC_WRITE_UNIT_EXCEEDED";
        case 0x15: return "OPERATION_DENIED";
        case 0x16: return "SGL_OFFSET_INVALID";
        case 0x18: return "HOST_ID_INCONSISTENT_FORMAT";
        case 0x19: return "KEEP_ALIVE_TIMER_EXPIRED";
        case 0x1a: return "KEEP_ALIVE_TIMEOUT_INVALID";
        case 0x1b: return "ABORTED_PREEMPT_AND_ABORT";
        case 0x1c: return "SANITIZE_FAILED";
        case 0x1d: return "SANITIZE_IN_PROGRESS";
        case 0x1e: return "SGL_DATA_BLOCK_GRANULARITY_INVALID";
        case 0x1f: return "COMMAND_NOT_SUPPORTED_FOR_QUEUE_IN_CMB";
        case 0x20: return "NAMESPACE_WRITE_PROTECTED";
        case 0x21: return "COMMAND_INTERRUPTED";
        case 0x22: return "TRANSIENT_TRANSPORT_ERROR";
        case 0x80: return "LBA_OUT_OF_RANGE";
        case 0x81: return "CAPACITY_EXCEEDED";
        case 0x82: return "NAMESPACE_NOT_READY";
        case 0x83: return "RESERVATION_CONFLICT";
        case 0x84: return "FORMAT_IN_PROGRESS";
        default:
            if (sc >= 0xc0) {
                return "VENDOR_SPECIFIC";
            }
            return "GENERIC_ERROR";
        }
    }
    if (sct == 1) {
        /* Command Specific Status (Figures 130/131) */
        switch (sc) {
        case 0x00: return "COMPLETION_QUEUE_INVALID";
        case 0x01: return "INVALID_QUEUE_IDENTIFIER";
        case 0x02: return "INVALID_QUEUE_SIZE";
        case 0x03: return "ABORT_LIMIT_EXCEEDED";
        case 0x05: return "ASYNC_EVENT_LIMIT_EXCEEDED";
        case 0x06: return "INVALID_FIRMWARE_SLOT";
        case 0x07: return "INVALID_FIRMWARE_IMAGE";
        case 0x08: return "INVALID_INTERRUPT_VECTOR";
        case 0x09: return "INVALID_LOG_PAGE";
        case 0x0a: return "INVALID_FORMAT";
        case 0x0b: return "FW_ACTIVATION_REQUIRES_CONVENTIONAL_RESET";
        case 0x0c: return "INVALID_QUEUE_DELETION";
        case 0x0d: return "FEATURE_NOT_SAVEABLE";
        case 0x0e: return "FEATURE_NOT_CHANGEABLE";
        case 0x0f: return "FEATURE_NOT_NAMESPACE_SPECIFIC";
        case 0x10: return "FW_ACTIVATION_REQUIRES_NVM_SUBSYSTEM_RESET";
        case 0x11: return "FW_ACTIVATION_REQUIRES_CONTROLLER_RESET";
        case 0x12: return "FW_ACTIVATION_REQUIRES_MAX_TIME_VIOLATION";
        case 0x13: return "FW_ACTIVATION_PROHIBITED";
        case 0x14: return "OVERLAPPING_RANGE";
        case 0x15: return "NAMESPACE_INSUFFICIENT_CAPACITY";
        case 0x16: return "NAMESPACE_IDENTIFIER_UNAVAILABLE";
        case 0x18: return "NAMESPACE_ALREADY_ATTACHED";
        case 0x19: return "NAMESPACE_IS_PRIVATE";
        case 0x1a: return "NAMESPACE_NOT_ATTACHED";
        case 0x1b: return "THIN_PROVISIONING_NOT_SUPPORTED";
        case 0x1c: return "CONTROLLER_LIST_INVALID";
        case 0x1d: return "DEVICE_SELF_TEST_IN_PROGRESS";
        case 0x1e: return "BOOT_PARTITION_WRITE_PROHIBITED";
        case 0x1f: return "INVALID_CONTROLLER_IDENTIFIER";
        case 0x20: return "INVALID_SECONDARY_CONTROLLER_STATE";
        case 0x21: return "INVALID_NUMBER_OF_CONTROLLER_RESOURCES";
        case 0x22: return "INVALID_RESOURCE_IDENTIFIER";
        case 0x23: return "SANITIZE_PROHIBITED_PMR_ENABLED";
        case 0x24: return "ANA_GROUP_IDENTIFIER_INVALID";
        case 0x25: return "ANA_ATTACH_FAILED";
        case 0x80: return "CONFLICTING_ATTRIBUTES";
        case 0x81: return "INVALID_PROTECTION_INFORMATION";
        case 0x82: return "ATTEMPTED_WRITE_TO_READ_ONLY_RANGE";
        default:
            if (sc >= 0xc0) {
                return "VENDOR_SPECIFIC";
            }
            return "COMMAND_SPECIFIC";
        }
    }
    if (sct == 2) {
        /* Media and Data Integrity Errors (Figure 133) */
        switch (sc) {
        case 0x80: return "WRITE_FAULT";
        case 0x81: return "UNRECOVERED_READ_ERROR";
        case 0x82: return "END_TO_END_GUARD_CHECK_ERROR";
        case 0x83: return "END_TO_END_APP_TAG_CHECK_ERROR";
        case 0x84: return "END_TO_END_REF_TAG_CHECK_ERROR";
        case 0x85: return "COMPARE_FAILURE";
        case 0x86: return "ACCESS_DENIED";
        case 0x87: return "DEALLOCATED_OR_UNWRITTEN_LB";
        default:
            if (sc >= 0xc0) {
                return "VENDOR_SPECIFIC";
            }
            return "MEDIA_ERROR";
        }
    }
    if (sct == 3) {
        /* Path Related Status (Figure 134) */
        switch (sc) {
        case 0x00: return "INTERNAL_PATH_ERROR";
        case 0x01: return "ASYMMETRIC_ACCESS_PERSISTENT_LOSS";
        case 0x02: return "ASYMMETRIC_ACCESS_INACCESSIBLE";
        case 0x03: return "ASYMMETRIC_ACCESS_TRANSITION";
        case 0x60: return "CONTROLLER_PATHING_ERROR";
        case 0x70: return "HOST_PATHING_ERROR";
        case 0x71: return "COMMAND_ABORTED_BY_HOST";
        default:
            if (sc >= 0xc0) {
                return "VENDOR_SPECIFIC";
            }
            return "PATH_ERROR";
        }
    }
    if (sct == 7) {
        return "VENDOR_SPECIFIC";
    }
    return "UNKNOWN_SCT";
}

const char *nvme_opcode_str(u8 opcode)
{
    /* Note: admin and I/O opcodes live in separate namespaces and overlap
 * numerically (e.g. 0x02 is both admin get-log-page and I/O read), so the
 * generic helper only names unambiguous I/O opcodes. */
    switch (opcode) {
    case NVME_IO_WRITE: return "write";
    case NVME_IO_READ:  return "read";
    case NVME_IO_WRITE_ZEROES: return "write-zeroes";
    case NVME_IO_DATASET_MGMT: return "dataset-mgmt";
    default: return "unknown";
    }
}
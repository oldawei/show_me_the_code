#ifndef NVME_H_
#define NVME_H_

#include "types.h"
#include "riscv32.h"
#include "pci.h"

/*
 * Minimal NVM Express (NVMe 1.4) PCIe controller driver.
 *
 * Scope: admin queue + one I/O submission/completion queue pair, identify,
 * raw admin passthrough and basic read/write/flush I/O commands. All DMA
 * buffers must live in 32-bit physical address space (the RISC-V virt
 * machine has RAM at 0x80000000, which fits).
 */

/* PCI ids: QEMU "nvme" device is 1b36:0010 (class 01:08:02) */
#define NVME_PCI_VENDOR_ID      0x1b36
#define NVME_PCI_DEVICE_ID      0x0010

/* Controller registers (BAR0, memory mapped, 64-bit) */
#define NVME_REG_CAP            0x00    /* 64-bit */
#define NVME_REG_VS             0x08    /* 32-bit */
#define NVME_REG_INTMS          0x0c
#define NVME_REG_INTMC          0x10
#define NVME_REG_CC             0x14
#define NVME_REG_CSTS           0x1c
#define NVME_REG_NSSR           0x20
#define NVME_REG_AQA            0x24
#define NVME_REG_ASQ            0x28    /* 64-bit */
#define NVME_REG_ACQ            0x30    /* 64-bit */
#define NVME_REG_DBS            0x1000  /* doorbells */

/* CC bits */
#define NVME_CC_EN              (1u << 0)
#define NVME_CC_CSS_NVM         (0u << 4)
#define NVME_CC_MPS_4K          (0u << 7)   /* memory page size 4 KiB */
#define NVME_CC_AMS_RR          (0u << 11)
#define NVME_CC_SHN_NORMAL      (1u << 14)
#define NVME_CC_IOSQES_64       (6u << 16)  /* 2^6 = 64 bytes */
#define NVME_CC_IOCQES_16       (4u << 20)  /* 2^4 = 16 bytes */

#define NVME_CSTS_RDY           (1u << 0)
#define NVME_CSTS_CFS           (1u << 1)
#define NVME_CSTS_SHST_MASK     (3u << 2)

/* Admin queue commands */
#define NVME_ADM_DELETE_SQ      0x00
#define NVME_ADM_CREATE_SQ      0x01
#define NVME_ADM_GET_LOG_PAGE   0x02
#define NVME_ADM_DELETE_CQ      0x04
#define NVME_ADM_CREATE_CQ      0x05
#define NVME_ADM_IDENTIFY       0x06
#define NVME_ADM_ABORT          0x08
#define NVME_ADM_SET_FEATURES   0x09
#define NVME_ADM_GET_FEATURES   0x0a
#define NVME_ADM_ASYNC_EVENT    0x0c
#define NVME_ADM_FW_COMMIT      0x10
#define NVME_ADM_FW_DOWNLOAD    0x11
#define NVME_ADM_DEV_SELF_TEST  0x14
#define NVME_ADM_NS_MGMT        0x15
#define NVME_ADM_KEEP_ALIVE     0x18
#define NVME_ADM_FORMAT_NVM     0x80

/* Format NVM CDW10: LBAF bits 3:0, MSET bits 5:4, PI bits 8:5, SES 11:9 */
#define NVME_FMT_FLBAS_MSET_SHIFT 4
#define NVME_FMT_PI_SHIFT       5
#define NVME_FMT_SES_SHIFT      9

/* NVM I/O commands */
#define NVME_IO_FLUSH           0x00
#define NVME_IO_WRITE           0x01
#define NVME_IO_READ            0x02
#define NVME_IO_WRITE_ZEROES    0x08
#define NVME_IO_DATASET_MGMT    0x09

/* Write Zeroes CDW12: NLB (0-based) bits 15:0, DEAC bits 26:25, FUA 30, LR 31 */
#define NVME_WZ_NLB_MASK        (0xffffu << 0)
#define NVME_WZ_DEAC_SHIFT      25
#define NVME_WZ_FUA             (1u << 30)
#define NVME_WZ_LR              (1u << 31)

/* Dataset Management CDW11: IDR bit0, IDW bit1, AD bit2, ranges in CDW10[7:0] */
#define NVME_DSM_IDR            (1u << 0)
#define NVME_DSM_IDW            (1u << 1)
#define NVME_DSM_AD             (1u << 2)

/* Dataset Management range entry (16 bytes, in the data buffer) */
struct nvme_dsm_range {
    u32 context_attrs;
    u32 nlb;                /* 0-based length in logical blocks */
    u64 slba;               /* starting LBA */
} __attribute__((packed));

/* ONCS feature bits (Identify Controller) */
#define NVME_ONCS_COMPARE           (1u << 0)
#define NVME_ONCS_WRITE_UNCOR       (1u << 1)
#define NVME_ONCS_DSM               (1u << 2)
#define NVME_ONCS_WRITE_ZEROES      (1u << 3)
#define NVME_ONCS_SAVE_SELECT       (1u << 4)
#define NVME_ONCS_RESERVATIONS      (1u << 5)
#define NVME_ONCS_TIMESTAMP         (1u << 6)
#define NVME_ONCS_VERIFY            (1u << 7)

/* Identify Controller VWC bit0: volatile write cache present */
#define NVME_VWC_PRESENT            (1u << 0)

/* SQE byte 1 (flags): PSDT bits 7:6 select PRP vs SGL data pointer */
#define NVME_SQE_PSDT_MASK      (3u << 6)
#define NVME_SQE_PSDT_PRP       (0u << 6)
#define NVME_SQE_PSDT_SGL       (1u << 6)

/* SGL descriptor type (high nibble of descriptor byte 15) */
#define NVME_SGL_TYPE_DATA_BLOCK    0x0
#define NVME_SGL_TYPE_BIT_BUCKET    0x1
#define NVME_SGL_TYPE_SEGMENT       0x2
#define NVME_SGL_TYPE_LAST_SEGMENT  0x3
#define NVME_SGL_TYPE_SHIFT         4
#define NVME_SGL_TYPE_CODE(t)       ((u8)((t) << NVME_SGL_TYPE_SHIFT))

/* Identify Controller SGLS: bit0 SGL supported for NVM command set */
#define NVME_SGLS_SGL_SUPPORTED     (1u << 0)

/* Driver SGL modes for the I/O queue */
enum nvme_sgl_mode {
    NVME_SGL_OFF        = 0,    /* use PRP */
    NVME_SGL_SINGLE     = 1,    /* one Data Block descriptor in SQE SGL1 */
    NVME_SGL_SEGMENT    = 2,    /* SQE SGL1 -> Last Segment with per-page DBs */
};

/* Identify CNS values */
#define NVME_ID_CNS_NS          0x00
#define NVME_ID_CNS_CTRL        0x01
#define NVME_ID_CNS_NS_ACTIVE   0x02
#define NVME_ID_CNS_ALL_NS      0x12

/* Features (FID) */
#define NVME_FID_POWER_MGMT     0x02
#define NVME_FID_TEMP_THRESH    0x04
#define NVME_FID_NUM_QUEUES     0x07
#define NVME_FID_IRQ_COALESC    0x08

/* Queue depth: must fit in one 4 KiB page per queue allocation */
#define NVME_QUEUE_DEPTH        16
#define NVME_IO_QUEUE_DEPTH     16

/* Driver return codes */
enum nvme_err {
    NVME_OK        = 0,
    NVME_E_ERROR   = -1,
    NVME_E_TIMEOUT = -2,
    NVME_E_NO_DEV  = -3,
    NVME_E_BAD_ARG = -4,
    NVME_E_STATUS  = -5,
    NVME_E_NOT_RDY = -6,
};

/* Busy-wait timeout for command completion (2 seconds @ D_CLOCK_RATE) */
#define NVME_TIMEOUT_TICKS  (2 * D_CLOCK_RATE)

/* Completion DW3: bits 31:17 status field, bit 16 phase tag, status = DW3>>17 */
#define NVME_STATUS_PHASE       (1u << 0)
#define NVME_SCT(x)             ((((x) & 0x7e00u)) >> 9)
#define NVME_SC(x)              ((((x) & 0x01feu)) >> 1)

#define NVME_CQE_STATUS_PASS(p) (((p) & 1u))

struct nvme_completion {
    u32 result;
    u32 rsvd0;
    u16 sq_head;
    u16 sq_id;
    u16 cid;
    u16 status;     /* bit 0 is phase tag, bits 15:1 status field */
} __attribute__((packed));

struct nvme_sqe {
    u8  opcode;
    u8  flags;
    u16 cid;
    u32 nsid;
    u32 rsvd[2];
    u64 mptr;
    u64 prp1;
    u64 prp2;
    u32 cdw10;
    u32 cdw11;
    u32 cdw12;
    u32 cdw13;
    u32 cdw14;
    u32 cdw15;
} __attribute__((packed));

/* One 4 KiB PRP list page: entries point at 4 KiB pages */
struct nvme_prp_list {
    u64 entries[512];
} __attribute__((packed));

/* Scatter-Gather List descriptor (NVMe 1.4, format 0): 16 bytes */
struct nvme_sgl_desc {
    u64 addr;
    u32 len;
    u8  rsvd[3];
    u8  type;
} __attribute__((packed));

/* Identify controller (NVMe 1.4; total 4096 bytes) */
struct nvme_id_ctrl {
    u16 vid;
    u16 ssvid;
    char sn[20];
    char mn[40];
    char fr[8];
    u8  rab;
    u8  ieee[3];
    u8  cmic;
    u8  mdts;
    u16 cntlid;
    u32 ver;
    u32 rtd3r;
    u32 rtd3e;
    u32 oaes;
    u32 ctratt;
    u8  rsvd100[156];
    u16 oacs;
    u8  acl;
    u8  aerl;
    u8  frmw;
    u8  lpa;
    u8  elpe;
    u8  npss;
    u8  avscc;
    u8  apsta;
    u16 wctemp;
    u16 cctemp;
    u16 mtfa;
    u32 hmpre;
    u32 hmmin;
    u8  tnvmcap[16];
    u8  rsvd296[216];
    u8  sqes;
    u8  cqes;
    u16 maxcmd;
    u32 nn;
    u16 oncs;
    u16 fuses;
    u8  fna;
    u8  vwc;
    u16 awun;
    u16 awupf;
    u8  nvscc;
    u8  rsvd531;
    u16 acwu;
    u16 rsvd534;
    u32 sgls;
    u8  rsvd540[4096 - 540];
} __attribute__((packed));

/* Identify namespace (NVMe 1.4; total 4096 bytes) */
struct nvme_id_ns {
    u64 nsze;       /* namespace size in logical blocks */
    u64 ncap;       /* namespace capacity */
    u64 nuse;       /* namespace utilisation */
    u8  nsfeat;
    u8  nlbaf;
    u8  flbas;
    u8  mc;
    u8  dpc;
    u8  dps;
    u8  nmic;
    u8  rescap;
    u8  fpi;
    u8  dlfeat;
    u8  rsvd34[94];
    struct {
        u16 ms;
        u8  lbads;
        u8  rp;
    } lbaf[16];
    u8  rsvd192[3904];
} __attribute__((packed));

/* Driver-owned controller state */
struct nvme_dev {
    int  present;
    int  io_ready;
    int  use_msix;
    int  msix_active;
    u32  pci_base;
    u32  bar0;
    u32  msix_pos;
    u32  msix_irq;
    u32  msix_size;
    struct pci_msix msix;
    u32  cap_lo;
    u32  cap_hi;
    u32  vs;
    u32  doorbell_stride;
    u32  timeout;

    /* admin queues */
    u16  asq_tail;
    u16  acq_head;
    u8   acq_phase;
    u16  next_cid;

    /* I/O queue pair 1 */
    u16  iosq_tail;
    u16  iocq_head;
    u8   iocq_phase;
    u16  iosq_id;
    u16  iocq_id;

    /* cached controller identity */
    u16  vid, ssvid;
    char sn[21];
    char mn[41];
    char fr[9];
    u32  ver;
    u32  nn;
    u32  mdts;
    u8   sqes;
    u8   cqes;
    u16  oncs;
    u16  vwc;
    u16  awun;
    u16  awupf;
    u16  maxcmd;
    u16  oacs;
    u8   lpa;
    u8   elpe;
    u8   frmw;
    u8   fna;
    u32  sgls;          /* Identify SGLS: bit0 SGL supported */

    /* SGL state / last SGL setup recorded by nvme_fill_sgl() */
    int  sgl_mode;      /* enum nvme_sgl_mode */
    u8   last_psdt;     /* PSDT bits of the last I/O SQE */
    u64  sgl_last_addr;
    u32  sgl_last_len;
    u32  sgl_last_descs;
    u64  sgl_last_seg_addr;
    u64  sgl_last_seg_len;
    u64  sgl_last_ent_addr[8];
    u32  sgl_last_ent_len[8];

    /* cached namespace 1 identity */
    u64  nsze;
    u64  ncap;
    u64  nuse;
    u8   nlbaf;
    u8   flbas;
    u8   lbaf_idx;
    u8   lbads;
    u32  lba_size;
    u8   lbaf_cap;      /* bitmask of supported LBA formats (lbads 9/12) */
    u64  nvmcap_lo;
    u64  nvmcap_hi;

    u16  last_status;
    volatile u32 irq_count;         /* total (admin + io) */
    volatile u32 admin_irq_count;
    volatile u32 io_irq_count;
    volatile u32 admin_irq_no;      /* MSI-X vector 0 irq number */
    volatile u32 io_irq_no;         /* MSI-X vector 1 irq number */

    /* Last PRP setup recorded by nvme_fill_prp(), used by the self-test */
    u64  prp_last_prp1;
    u64  prp_last_prp2;
    u32  prp_last_len;
    u32  prp_last_pages;
    u64  prp_last_list[8];
};

extern struct nvme_dev g_nvme;

/* Driver lifecycle */
int  nvme_probe(void);
int  nvme_init(void);
void nvme_shutdown(void);
int  nvme_is_ready(void);
int  nvme_irq_handler(int irq);
int  nvme_admin_irq_handler(int irq);
int  nvme_io_irq_handler(int irq);
/* Print controller capabilities (CAP/CC/CSTS/Identify/supported commands) */
void nvme_show_caps(void);

/* SGL support for the I/O queue */
int  nvme_sgl_supported(void);
int  nvme_set_sgl_mode(int mode);
int  nvme_get_sgl_mode(void);
const char *nvme_sgl_mode_str(int mode);

/* Admin interface */
int  nvme_identify(u8 cns, u32 nsid, void *buf);
int  nvme_identify_ctrl(struct nvme_id_ctrl *id);
int  nvme_identify_ns(u32 nsid, struct nvme_id_ns *id);
int  nvme_get_log_page(u32 nsid, u32 log_id, u32 numd, void *buf);
int  nvme_get_features(u32 fid, u32 sel, u32 *out);
int  nvme_set_features(u32 fid, u32 cdw11, u32 *out);
int  nvme_format_nvm(u32 nsid, u32 lbaf, u32 mset, u32 pi, u32 ses);
int  nvme_admin_passthrough(const struct nvme_sqe *cmd, void *data,
                            u32 data_len, u32 *result);

/* Format/lba helpers */
u32  nvme_lba_size(void);
int  nvme_lbaf_for_size(u32 bytes);

/* I/O interface */
int  nvme_read(u32 nsid, u64 lba, u32 nlb, void *buf);
int  nvme_write(u32 nsid, u64 lba, u32 nlb, const void *buf);
int  nvme_flush(u32 nsid);
/* Write Zeroes: zero nlb logical blocks starting at lba; deac=1 deallocates */
int  nvme_write_zeroes(u32 nsid, u64 lba, u32 nlb, int deac);
/* Dataset Management / deallocate: ranges of (slba, nlb) */
int  nvme_dataset_mgmt(u32 nsid, const struct nvme_dsm_range *ranges,
                       u32 nranges, int deallocate, int idr, int idw, int ad);
int  nvme_deallocate(u32 nsid, u64 lba, u32 nlb);
/* Capability helpers for the above commands (from ONCS / VWC) */
int  nvme_write_zeroes_supported(void);
int  nvme_dsm_supported(void);
int  nvme_write_cache_present(void);
int  nvme_io_passthrough(u32 nsid, u8 opcode, u64 lba, u16 nlb,
                         void *data, u32 data_len, u32 *result);

/* Utilities */
const char *nvme_status_str(u16 status);
const char *nvme_opcode_str(u8 opcode);

/* Pre-CLI self-test: returns 0 when all checks pass */
int  nvme_selftest(void);

#endif /* NVME_H_ */
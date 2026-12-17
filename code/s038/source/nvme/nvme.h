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
#define NVME_CSTS_NSSRO         (1u << 4)
#define NVME_CSTS_PP            (1u << 5)

/*
 * Admin command opcodes (NVMe 1.4c Figure 141 / Figure 142).
 */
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
#define NVME_ADM_NS_MGMT        0x0d
#define NVME_ADM_FW_COMMIT      0x10
#define NVME_ADM_FW_DOWNLOAD    0x11
#define NVME_ADM_DEV_SELF_TEST  0x14
#define NVME_ADM_NS_ATTACH      0x15
#define NVME_ADM_KEEP_ALIVE     0x18
#define NVME_ADM_DIRECTIVE_SEND 0x19
#define NVME_ADM_DIRECTIVE_RECV 0x1a
#define NVME_ADM_VIRT_MGMT      0x1c
#define NVME_ADM_NVME_MI_SEND   0x1d
#define NVME_ADM_NVME_MI_RECV   0x1e
#define NVME_ADM_DBBUF_CONFIG   0x7c
#define NVME_ADM_FORMAT_NVM     0x80
#define NVME_ADM_SECURITY_SEND  0x81
#define NVME_ADM_SECURITY_RECV  0x82
#define NVME_ADM_SANITIZE       0x84
#define NVME_ADM_GET_LBA_STATUS 0x86

/*
 * Format NVM CDW10 (NVMe 1.4c Figure 332):
 *   bits 3:0  LBAF
 *   bit 4     MSET (1 bit: 1 = metadata in extended LBA)
 *   bits 7:5  PI   (0 = disabled, 1..3 = Type 1..3)
 *   bit 8     PIL  (protection information location)
 *   bits 11:9 SES  (0 = none, 1 = user data erase, 2 = crypto erase)
 */
#define NVME_FMT_FLBAS_MSET_SHIFT 4
#define NVME_FMT_PI_SHIFT       5
#define NVME_FMT_PIL_SHIFT      8
#define NVME_FMT_SES_SHIFT      9

/* NVM I/O commands */
#define NVME_IO_FLUSH           0x00
#define NVME_IO_WRITE           0x01
#define NVME_IO_READ            0x02
#define NVME_IO_WRITE_ZEROES    0x08
#define NVME_IO_DATASET_MGMT    0x09

/* Write Zeroes CDW12: NLB (0-based) bits 15:0, DEAC bit 25, FUA 30, LR 31 */
#define NVME_WZ_NLB_MASK        (0xffffu << 0)
#define NVME_WZ_DEAC_SHIFT      25
#define NVME_WZ_FUA             (1u << 30)
#define NVME_WZ_LR              (1u << 31)

/* Dataset Management CDW11: IDR bit0, IDW bit1, AD bit2, ranges in CDW10[7:0] */
#define NVME_DSM_IDR            (1u << 0)
#define NVME_DSM_IDW            (1u << 1)
#define NVME_DSM_AD             (1u << 2)

/*
 * Dataset Management range entry (16 bytes, in the data buffer; NVMe 1.4c
 * Figure 370). Note: the length in logical blocks is a 1-based value
 * (value 1 means one logical block), unlike NLB in Read/Write commands.
 */
struct nvme_dsm_range {
    u32 context_attrs;
    u32 nlb;                /* 1-based length in logical blocks */
    u64 slba;               /* starting LBA */
} __attribute__((packed));

/*
 * ONCS (Optional NVM Command Support, Identify Controller bytes 521:520):
 *   bit0 Compare                 bit4 Save field/Select field non-zero
 *   bit1 Write Uncorrectable     bit5 Reservations
 *   bit2 Dataset Management      bit6 Timestamp
 *   bit3 Write Zeroes            bit7 Verify
 *   bits 15:8 reserved
 */
#define NVME_ONCS_COMPARE           (1u << 0)
#define NVME_ONCS_WRITE_UNCOR       (1u << 1)
#define NVME_ONCS_DSM               (1u << 2)
#define NVME_ONCS_WRITE_ZEROES      (1u << 3)
#define NVME_ONCS_SAVE_SELECT       (1u << 4)
#define NVME_ONCS_RESERVATIONS      (1u << 5)
#define NVME_ONCS_TIMESTAMP         (1u << 6)
#define NVME_ONCS_VERIFY            (1u << 7)
#define NVME_ONCS_RESERVED_MASK     0xff00u

/* FUSES (Fused Operation Support): bit0 Compare and Write fused operation */
#define NVME_FUSES_COMPARE_WRITE    (1u << 0)

/*
 * FNA (Format NVM Attributes):
 *   bit0 format (excluding secure erase) applies to all namespaces
 *   bit1 secure erase applies to all namespaces
 *   bit2 cryptographic erase supported as part of secure erase
 *   bits 7:3 reserved
 */
#define NVME_FNA_FORMAT_ALL_NS      (1u << 0)
#define NVME_FNA_SECURE_ERASE_ALL_NS (1u << 1)
#define NVME_FNA_CRYPTO_ERASE       (1u << 2)

/* OACS (Optional Admin Command Support) bits (NVMe 1.4c bytes 257:256) */
#define NVME_OACS_SECURITY          (1u << 0)
#define NVME_OACS_FORMAT_NVM        (1u << 1)
#define NVME_OACS_FIRMWARE          (1u << 2)
#define NVME_OACS_NS_MGMT           (1u << 3)
#define NVME_OACS_SELF_TEST         (1u << 4)
#define NVME_OACS_DIRECTIVES        (1u << 5)
#define NVME_OACS_NVME_MI           (1u << 6)
#define NVME_OACS_VIRT_MGMT         (1u << 7)
#define NVME_OACS_DBBUF             (1u << 8)
#define NVME_OACS_GET_LBA_STATUS    (1u << 9)

/* LPA (Log Page Attributes) bits (NVMe 1.4c byte 261) */
#define NVME_LPA_SMART_PER_NS       (1u << 0)
#define NVME_LPA_EFFECTS_LOG        (1u << 1)
#define NVME_LPA_EXTENDED_DATA      (1u << 2)
#define NVME_LPA_TELEMETRY          (1u << 3)
#define NVME_LPA_PERSISTENT_EVENT   (1u << 4)

/* Identify Controller VWC byte 525 */
#define NVME_VWC_PRESENT            (1u << 0)
#define NVME_VWC_FLUSH_NSID_MASK    (3u << 1)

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

/*
 * Identify Controller SGLS (SGL Support) field, NVMe 1.4 figure SGLS:
 *   bits 1:0   NVM command set SGL support:
 *                00b = SGLs not supported
 *                01b = SGLs supported, no alignment/granularity requirement
 *                10b = SGLs supported, dword alignment/granularity requirement
 *                11b = reserved
 *   bit 2      Keyed SGL Data Block descriptor supported
 *   bits 15:3  reserved
 *   bit 16     SGL Bit Bucket descriptor supported
 *   bit 17     byte aligned contiguous physical metadata buffer supported
 *   bit 18     SGL length larger than the data to transfer supported
 *   bit 19     MPTR with an SGL segment holding one qword-aligned descriptor
 *   bit 20     Address field offset in SGL Data Block/Segment descriptors
 *   bit 21     Transport SGL Data Block descriptor supported
 *   bits 31:22 reserved
 */
#define NVME_SGLS_NVM_MASK              (3u << 0)
#define NVME_SGLS_NVM_NONE              0u
#define NVME_SGLS_NVM_SUPPORTED         1u
#define NVME_SGLS_NVM_DWORD_ALIGNED     2u
#define NVME_SGLS_KEYED_SGL             (1u << 2)
#define NVME_SGLS_BITBUCKET             (1u << 16)
#define NVME_SGLS_METADATA_BYTE_ALIGNED (1u << 17)
#define NVME_SGLS_SGL_LEN_LARGER        (1u << 18)
#define NVME_SGLS_MPTR_SGL_QWORD        (1u << 19)
#define NVME_SGLS_ADDR_OFFSET           (1u << 20)
#define NVME_SGLS_TRANSPORT_DB          (1u << 21)

/* Driver SGL modes for the I/O queue */
enum nvme_sgl_mode {
    NVME_SGL_OFF        = 0,    /* use PRP */
    NVME_SGL_SINGLE     = 1,    /* one Data Block descriptor in SQE SGL1 */
    NVME_SGL_SEGMENT    = 2,    /* SQE SGL1 -> Last Segment with per-page DBs */
};

/* Identify CNS values (NVMe 1.4c Figure 248) */
#define NVME_ID_CNS_NS              0x00  /* Identify Namespace (NSID) */
#define NVME_ID_CNS_CTRL            0x01  /* Identify Controller */
#define NVME_ID_CNS_NS_ACTIVE       0x02  /* Active Namespace ID list */
#define NVME_ID_CNS_NS_DESC         0x03  /* Namespace Identification Descriptor list */
#define NVME_ID_CNS_NVMSET_LIST     0x04  /* NVM Set List */
#define NVME_ID_CNS_ALLOC_NS        0x10  /* Allocated Namespace ID list */
#define NVME_ID_CNS_ALLOC_NS_ID     0x11  /* Allocated Namespace structure */
#define NVME_ID_CNS_CTRL_LIST_NS    0x12  /* Controller List (attached to NS) */
#define NVME_ID_CNS_CTRL_LIST       0x13  /* Controller List (NVM subsystem) */
#define NVME_ID_CNS_PRIMARY_CTRL    0x14  /* Primary Controller Capabilities */
#define NVME_ID_CNS_SECONDARY_CTRL  0x15  /* Secondary Controller list */
#define NVME_ID_CNS_NS_GRANULARITY  0x16  /* Namespace Granularity List */
#define NVME_ID_CNS_UUID_LIST       0x17  /* UUID List */

/* Features (FID) */
#define NVME_FID_ARB            0x01
#define NVME_FID_POWER_MGMT     0x02
#define NVME_FID_TEMP_THRESH    0x04
#define NVME_FID_ERR_RECOVERY   0x05
#define NVME_FID_VOLATILE_WC    0x06
#define NVME_FID_NUM_QUEUES     0x07
#define NVME_FID_IRQ_COALESC    0x08
#define NVME_FID_IRQ_VECTOR_CFG 0x09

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

/*
 * Completion DW3 word (16-bit status word as stored in the CQE):
 *   bit 0     Phase Tag (P)
 *   bits 8:1  Status Code (SC)
 *   bits 11:9 Status Code Type (SCT)
 *   bits 13:12 Command Retry Delay (CRD)
 *   bit 14    More (M)
 *   bit 15    Do Not Retry (DNR)
 * (DW3 bits 31:17 = Status Field; see NVMe 1.4c Figures 125/126.)
 */
#define NVME_STATUS_PHASE       (1u << 0)
#define NVME_STATUS_DNR         (1u << 15)
#define NVME_STATUS_M           (1u << 14)
#define NVME_STATUS_CRD_MASK    (3u << 12)
#define NVME_SCT_MASK           0x0e00u
#define NVME_SC_MASK            0x01feu
#define NVME_SCT(x)             ((((x) & NVME_SCT_MASK)) >> 9)
#define NVME_SC(x)              ((((x) & NVME_SC_MASK)) >> 1)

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
    u16  fuses;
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

/*
 * Driver lifecycle
 *
 * All functions return NVME_OK (0) or a negative enum nvme_err value unless
 * noted otherwise. The driver is a singleton operating on g_nvme; calls are
 * synchronous (one command in flight per queue) and must be serialised by
 * the caller.
 */

/*
 * Locate the NVMe PCI function (1b36:0010), map its BAR0 and set up MSI-X.
 * Returns NVME_OK on success, NVME_E_NO_DEV if the device is absent or
 * negative on error. Idempotent: a second call after a successful probe
 * returns NVME_OK without re-programming BARs.
 */
int  nvme_probe(void);

/*
 * Bring the controller to a working state: disable, program AQA/ASQ/ACQ,
 * enable CC, Identify Controller/Namespace, create the I/O queue pair.
 * Probes the device first if needed. Returns NVME_OK or a negative error.
 */
int  nvme_init(void);

/*
 * Flush cached data (best effort), request a normal shutdown (CC.SHN),
 * disable the controller and close the MSI-X vectors. Safe to call when the
 * device is not present (no-op). A later nvme_init() re-arms MSI-X.
 */
void nvme_shutdown(void);

/*
 * Non-zero when the controller is initialised and the I/O queue pair is
 * usable; 0 before nvme_init() succeeded or after nvme_shutdown().
 */
int  nvme_is_ready(void);

/*
 * Interrupt handlers. Registered with APLIC/IMSIC as MSI-X vector 0
 * (admin) and vector 1 (I/O). Only count notifications; completions are
 * still reaped by polling. Return 0.
 *  irq - interrupt number delivered by the IMSIC (unused, for signature)
 */
int  nvme_irq_handler(int irq);
int  nvme_admin_irq_handler(int irq);
int  nvme_io_irq_handler(int irq);

/* Print controller capabilities (CAP/CC/CSTS/Identify/supported commands) */
void nvme_show_caps(void);

/* SGL support for the I/O queue */

/* Non-zero when SGLS bits1:0 advertise NVM command set SGL support (01b/10b). */
int  nvme_sgl_supported(void);

/* SGLS bits1:0 raw value (0..3): 0 none, 1 no alignment req, 2 dword aligned */
u32  nvme_sgl_nvm_mode(void);

/* Non-zero when Identify SGLS bit16 advertises SGL Bit Bucket descriptors. */
int  nvme_sgl_bitbucket_supported(void);

/* Non-zero when Identify SGLS bit2 advertises Keyed SGL Data Block descriptors. */
int  nvme_sgl_keyed_supported(void);

/*
 * Select the data-pointer mode used by I/O commands.
 *  mode - enum nvme_sgl_mode: NVME_SGL_OFF (PRP), NVME_SGL_SINGLE or
 *         NVME_SGL_SEGMENT.
 * Returns NVME_OK, NVME_E_BAD_ARG for an unknown mode, or NVME_E_ERROR when
 * SGL is selected but the controller does not support it.
 */
int  nvme_set_sgl_mode(int mode);

/* Current I/O data-pointer mode (enum nvme_sgl_mode). */
int  nvme_get_sgl_mode(void);

/* Human-readable name for a mode ("prp", "sgl-single", "sgl-segment"). */
const char *nvme_sgl_mode_str(int mode);

/* Admin interface */

/*
 * Identify (admin opcode 0x06).
 *  cns  - Identify CNS value (NVME_ID_CNS_NS, NVME_ID_CNS_CTRL, ...)
 *  nsid - namespace id (0 for controller identify)
 *  buf  - 4 KiB, 4 KiB-aligned output buffer for the 4096-byte structure
 * Returns NVME_OK or a negative error; NVME_E_BAD_ARG if buf is NULL or
 * not page aligned.
 */
int  nvme_identify(u8 cns, u32 nsid, void *buf);

/*
 * Identify Controller wrapper. id must point at a 4 KiB-aligned 4096-byte
 * buffer; the result is copied into struct nvme_id_ctrl.
 */
int  nvme_identify_ctrl(struct nvme_id_ctrl *id);

/*
 * Identify Namespace wrapper. nsid is the namespace id (1 for /dev/nvme0n1);
 * id must be 4 KiB-aligned and receive the 4096-byte identify structure.
 */
int  nvme_identify_ns(u32 nsid, struct nvme_id_ns *id);

/*
 * Get Log Page (admin opcode 0x02).
 *  nsid   - namespace id, or 0xffffffff for controller-wide logs
 *  log_id - log page identifier (LID), e.g. 0x01 error, 0x02 SMART, 0x05
 *           commands supported and effects
 *  numd   - number of 32-bit dwords minus one (0-based); bytes = (numd+1)*4
 *  buf    - 4 KiB-aligned output buffer large enough for (numd+1)*4 bytes
 * Returns NVME_OK or a negative error.
 */
int  nvme_get_log_page(u32 nsid, u32 log_id, u32 numd, void *buf);

/*
 * Get Features (admin opcode 0x0a).
 *  fid - Feature Identifier (FID), e.g. NVME_FID_NUM_QUEUES
 *  sel - Select field (0=current, 1=default, 2=saved, 3=supported)
 *  out - optional pointer receiving the 32-bit result (may be NULL)
 * Returns NVME_OK or a negative error.
 */
int  nvme_get_features(u32 fid, u32 sel, u32 *out);

/*
 * Set Features (admin opcode 0x09).
 *  fid    - Feature Identifier (FID)
 *  cdw11  - 32-bit feature-specific value written to CDW11
 *  out    - optional pointer receiving the command result (may be NULL)
 * Returns NVME_OK or a negative error.
 */
int  nvme_set_features(u32 fid, u32 cdw11, u32 *out);

/*
 * Format NVM (admin opcode 0x80).
 *  nsid - namespace to format (1 for /dev/nvme0n1)
 *  lbaf - LBA format index (use nvme_lbaf_for_size() to find one)
 *  mset - metadata setting (0 = transferred as part of LBA)
 *  pi   - protection information setting (0 = disabled)
 *  ses  - secure erase setting (0 none, 1 user data erase, 2 crypto erase)
 * On success the namespace identity cache (lba_size/lbads/nsze) is refreshed;
 * the namespace contents are erased. Returns NVME_OK or negative error.
 */
int  nvme_format_nvm(u32 nsid, u32 lbaf, u32 mset, u32 pi, u32 ses);

/*
 * Raw admin command passthrough.
 *  cmd      - SQE template; cid and PRP/SGL fields are filled by the driver
 *  data     - optional 4 KiB-aligned DMA buffer (ignored when NULL)
 *  data_len - length of data in bytes (0 when no data transfer)
 *  result   - optional pointer receiving CQE DW0 (result) (may be NULL)
 * Returns NVME_OK or a negative error.
 */
int  nvme_admin_passthrough(const struct nvme_sqe *cmd, void *data,
                            u32 data_len, u32 *result);

/* Format/lba helpers */

/* Active logical block size in bytes (512/1024/2048/4096); 0 if unknown. */
u32  nvme_lba_size(void);

/*
 * Maximum data transfer size in bytes derived from Identify MDTS and the
 * controller's minimum memory page size (CAP.MPSMIN): 2^MDTS * (4096 <<
 * MPSMIN). Returns 0 when MDTS is 0 (no limit). Capped at 0xffffffff.
 */
u32  nvme_mdts_bytes(void);

/* Non-zero when a data transfer of len bytes is allowed by MDTS (always
 * true when MDTS is 0 / no limit). */
int  nvme_mdts_fits(u32 len);

/*
 * Find the LBA format index whose block size equals bytes by re-reading
 * Identify Namespace for nsid 1. Returns the index (>= 0) or -1 if the
 * namespace does not offer that block size or identify fails.
 */
int  nvme_lbaf_for_size(u32 bytes);

/* I/O interface */

/*
 * Read nlb logical blocks starting at lba into buf (I/O opcode 0x02).
 *  nsid - namespace id (1)
 *  lba  - starting logical block address (64-bit)
 *  nlb  - number of logical blocks, >= 1; lba+nlb must not exceed nsze
 *  buf  - 4 KiB-aligned buffer of at least nlb * lba_size bytes
 * Uses the configured data-pointer mode (PRP or SGL).
 * Returns NVME_OK, NVME_E_BAD_ARG for invalid arguments, NVME_E_NOT_RDY if
 * the controller is not ready, or NVME_E_STATUS/TIMEOUT from the device.
 */
int  nvme_read(u32 nsid, u64 lba, u32 nlb, void *buf);

/*
 * Write nlb logical blocks starting at lba from buf (I/O opcode 0x01).
 * Parameters and return values match nvme_read(); buf must stay valid until
 * the call returns.
 */
int  nvme_write(u32 nsid, u64 lba, u32 nlb, const void *buf);

/*
 * Flush the namespace write cache (I/O opcode 0x00).
 *  nsid - namespace id (1)
 * Returns NVME_OK or a negative error.
 */
int  nvme_flush(u32 nsid);

/*
 * Write Zeroes (I/O opcode 0x08): zero nlb logical blocks starting at lba.
 *  nsid - namespace id (1)
 *  lba  - starting LBA
 *  nlb  - number of blocks, 1..65536; lba+nlb must not exceed nsze
 *  deac - non-zero sets the DEAC bit requesting deallocation of the blocks
 * Requires ONCS Write Zeroes support. No data buffer is transferred.
 * Returns NVME_OK, NVME_E_BAD_ARG, NVME_E_NOT_RDY or NVME_E_ERROR.
 */
int  nvme_write_zeroes(u32 nsid, u64 lba, u32 nlb, int deac);

/*
 * Dataset Management / deallocate (I/O opcode 0x09).
 *  nsid       - namespace id (1)
 *  ranges     - 4 KiB-aligned array of range descriptors (slba, 0-based nlb)
 *  nranges    - number of range descriptors, 1..256
 *  deallocate - non-zero requests deallocation (sets the AD attribute bit)
 *  idr/idw    - non-zero sets the IDR / IDW attribute bits
 *  ad         - non-zero sets the AD attribute bit explicitly
 * Each range must lie inside the namespace. Deallocation is advisory per
 * the NVMe spec: the backend may keep old data or return zeros.
 * Returns NVME_OK, NVME_E_BAD_ARG, NVME_E_NOT_RDY or NVME_E_ERROR.
 */
int  nvme_dataset_mgmt(u32 nsid, const struct nvme_dsm_range *ranges,
                       u32 nranges, int deallocate, int idr, int idw, int ad);

/*
 * Deallocate a single contiguous range (nsid, lba, nlb blocks) using a
 * driver-owned aligned range descriptor. nlb is 1..65536.
 */
int  nvme_deallocate(u32 nsid, u64 lba, u32 nlb);

/* Capability helpers for the above commands (from ONCS / VWC / FNA) */

/* Non-zero when Identify ONCS advertises the respective command. */
int  nvme_write_zeroes_supported(void);
int  nvme_dsm_supported(void);

/* Non-zero when Identify VWC bit0 reports a volatile write cache. */
int  nvme_write_cache_present(void);

/* Non-zero when FNA bit2 reports cryptographic erase support. */
int  nvme_crypto_erase_supported(void);

/*
 * Raw I/O command passthrough.
 *  nsid     - namespace id
 *  opcode   - NVM command opcode (e.g. 0x01 write, 0x02 read)
 *  lba      - starting LBA
 *  nlb      - number of logical blocks (0 for no data / non-RW commands)
 *  data     - optional 4 KiB-aligned DMA buffer (ignored when NULL)
 *  data_len - length of data in bytes
 *  result   - optional pointer receiving CQE DW0 (may be NULL)
 * Returns NVME_OK or a negative error.
 */
int  nvme_io_passthrough(u32 nsid, u8 opcode, u64 lba, u16 nlb,
                         void *data, u32 data_len, u32 *result);

/* Utilities */

/* Human-readable text for a completion status field (bit0 phase ignored). */
const char *nvme_status_str(u16 status);

/* Human-readable name for an unambiguous NVM I/O opcode. */
const char *nvme_opcode_str(u8 opcode);

/* Pre-CLI self-test: returns 0 when all checks pass */
int  nvme_selftest(void);

#endif /* NVME_H_ */
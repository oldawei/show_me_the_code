#include <string.h>
#include "riscv.h"
#include "printf/printf.h"
#include "nvme.h"

/*
 * NVMe controller capability dump.
 *
 * Decodes:
 *  - PCI identity and BAR0/MSI-X state (driver side)
 *  - CAP (controller capabilities) register fields
 *  - CC (controller configuration) and CSTS (controller status) fields
 *  - VS (NVMe version)
 *  - Identify Controller capability fields: MDTS, SQES/CQES, NN, OACS,
 *    ONCS, FNA, VWC, AWUN/AWUPF, LPA, ELPE
 *  - Active namespace geometry
 *  - Supported Admin and I/O commands from the Commands Supported and
 *    Effects log page (LID 0x05)
 */

static const char *adm_opcode_name(u8 op)
{
    switch (op) {
    case 0x00: return "Delete I/O Submission Queue";
    case 0x01: return "Create I/O Submission Queue";
    case 0x02: return "Get Log Page";
    case 0x04: return "Delete I/O Completion Queue";
    case 0x05: return "Create I/O Completion Queue";
    case 0x06: return "Identify";
    case 0x08: return "Abort";
    case 0x09: return "Set Features";
    case 0x0a: return "Get Features";
    case 0x0c: return "Asynchronous Event Request";
    case 0x0d: return "Namespace Management";
    case 0x10: return "Firmware Commit";
    case 0x11: return "Firmware Image Download";
    case 0x14: return "Device Self-test";
    case 0x15: return "Namespace Attachment";
    case 0x18: return "Keep Alive";
    case 0x19: return "Directive Send";
    case 0x1a: return "Directive Receive";
    case 0x1c: return "Virtualization Management";
    case 0x1d: return "NVMe-MI Send";
    case 0x1e: return "NVMe-MI Receive";
    case 0x7c: return "Doorbell Buffer Config";
    case 0x80: return "Format NVM";
    case 0x81: return "Security Send";
    case 0x82: return "Security Receive";
    case 0x84: return "Sanitize";
    case 0x86: return "Get LBA Status";
    default:   return "reserved/vendor";
    }
}

static const char *io_opcode_name(u8 op)
{
    switch (op) {
    case 0x00: return "Flush";
    case 0x01: return "Write";
    case 0x02: return "Read";
    case 0x04: return "Write Uncorrectable";
    case 0x05: return "Compare";
    case 0x08: return "Write Zeroes";
    case 0x09: return "Dataset Management";
    case 0x0c: return "Verify";
    case 0x0d: return "Reservation Register";
    case 0x0e: return "Reservation Report";
    case 0x11: return "Reservation Acquire";
    case 0x15: return "Reservation Release";
    default:   return "reserved/vendor";
    }
}

static void print_bit_list(const char *title, u32 bits, const char *const *names,
                           int nbits)
{
    int first = 1;
    printf("  %-10s: 0x%08x", title, bits);
    for (int i = 0; i < nbits; ++i) {
        if (bits & (1u << i)) {
            printf("%s%s", first ? " (" : ", ", names[i]);
            first = 0;
        }
    }
    printf("%s\n", first ? "" : ")");
}

static void show_cap_reg(u32 cap_lo, u32 cap_hi)
{
    u64 cap = ((u64)cap_hi << 32) | cap_lo;
    u32 mqes = cap_lo & 0xffffu;
    u32 cqr = (cap_lo >> 16) & 1u;
    u32 to = (cap_lo >> 24) & 0xffu;
    u32 dstrd = cap_hi & 0xfu;
    u32 nssrs = (cap_hi >> 4) & 1u;
    u32 css = ((cap_hi >> 5) & 0xffu);      /* bits 44:37 */
    u32 bps = (cap_hi >> 13) & 1u;          /* bit 45 */
    u32 mpsmin = (cap_hi >> 16) & 0xfu;     /* bits 51:48 */
    u32 mpsmax = (cap_hi >> 20) & 0xfu;     /* bits 55:52 */
    u32 pmrs = (cap_hi >> 24) & 1u;        /* bit 56 */
    u32 cmbs = (cap_hi >> 25) & 1u;        /* bit 57 */

    printf("CAP register: 0x%08x%08x\n", cap_hi, cap_lo);
    printf("  MQES    : %u (max queue entries, 0-based=%u)\n", mqes + 1, mqes);
    printf("  CQR     : %u (%s)\n", cqr,
           cqr ? "contiguous queues required" : "contiguous queues not required");
    printf("  TO      : %u (%u ms, 500ms units)\n", to, to * 500u);
    printf("  DSTRD   : %u (doorbell stride %u bytes)\n", dstrd, 4u << dstrd);
    printf("  NSSRS   : %u (%s)\n", nssrs,
           nssrs ? "NVM subsystem reset supported" : "not supported");
    printf("  CSS     : 0x%02x (", css);
    if (css & 0x01u) {
        printf("NVM");
    }
    if (css & 0x80u) {
        printf("%sno I/O command set (admin only)", (css & 0x01u) ? ", " : "");
    }
    if (css == 0) {
        printf("none");
    }
    if (css & 0x7eu) {
        printf("%sreserved bits 0x%02x set", (css & 0x81u) ? ", " : "",
               css & 0x7eu);
    }
    printf(")\n");
    printf("  BPS     : %u (%s)\n", bps,
           bps ? "boot partition skip" : "no boot partition skip");
    printf("  MPSMIN  : %u (min page %u bytes)\n", mpsmin, 4096u << mpsmin);
    printf("  MPSMAX  : %u (max page %u bytes)\n", mpsmax, 4096u << mpsmax);
    printf("  PMRS    : %u (%s)\n", pmrs,
           pmrs ? "persistent memory region supported" : "no PMR");
    printf("  CMBS    : %u (%s)\n", cmbs,
           cmbs ? "controller memory buffer supported" : "no CMB");
    (void)cap;
}

static void show_cc_reg(u32 cc, u32 csts)
{
    u32 en = cc & 1u;
    u32 css = (cc >> 4) & 7u;
    u32 mps = (cc >> 7) & 0xfu;
    u32 ams = (cc >> 11) & 7u;
    u32 shn = (cc >> 14) & 3u;
    u32 iosqes = (cc >> 16) & 0xfu;
    u32 iocqes = (cc >> 20) & 0xfu;

    printf("CC register: 0x%08x\n", cc);
    printf("  EN      : %u (%s)\n", en, en ? "enabled" : "disabled");
    printf("  CSS     : %u (%s)\n", css,
           css == 0 ? "NVM command set" :
           css == 7 ? "admin command set only" : "reserved");
    printf("  MPS     : %u (memory page %u bytes)\n", mps, 4096u << mps);
    printf("  AMS     : %u (%s)\n", ams,
           ams == 0 ? "round robin" :
           ams == 1 ? "weighted RR with urgent" : "reserved");
    printf("  SHN     : %u (%s)\n", shn,
           shn == 0 ? "no shutdown" :
           shn == 1 ? "normal shutdown" :
           shn == 2 ? "abrupt shutdown" : "reserved");
    printf("  IOSQES  : %u (submission queue entry %u bytes)\n",
           iosqes, 1u << iosqes);
    printf("  IOCQES  : %u (completion queue entry %u bytes)\n",
           iocqes, 1u << iocqes);
    printf("CSTS register: 0x%08x\n", csts);
    printf("  RDY     : %u (%s)\n", csts & 1u,
           (csts & 1u) ? "ready" : "not ready");
    printf("  CFS     : %u (%s)\n", (csts >> 1) & 1u,
           ((csts >> 1) & 1u) ? "controller fatal status" : "ok");
    printf("  SHST    : %u (%s)\n", (csts >> 2) & 3u,
           ((csts >> 2) & 3u) == 0 ? "no shutdown" :
           ((csts >> 2) & 3u) == 1 ? "shutdown in progress" :
           ((csts >> 2) & 3u) == 2 ? "shutdown complete" : "reserved");
}

static void show_identify_caps(void)
{
    static const char *const oncs_names[8] = {
        "Compare", "Write Uncorrectable", "Dataset Management",
        "Write Zeroes", "Save/Select field non-zero", "Reservations",
        "Timestamp", "Verify"
    };
    static const char *const oacs_names[10] = {
        "Security Send/Recv", "Format NVM", "Firmware",
        "Namespace Management", "Device Self-test", "Directives",
        "NVMe-MI Send/Recv", "Virtualization Mgmt",
        "Doorbell Buffer Config", "Get LBA Status"
    };
    static const char *const lpa_names[5] = {
        "SMART/Health per namespace", "Commands Supported & Effects log",
        "Extended data for Get Log Page", "Telemetry",
        "Persistent Event Log"
    };

    u32 max_xfer = nvme_mdts_bytes();
    printf("Identify Controller capabilities:\n");
    printf("  VID/SSVID : 0x%04x/0x%04x  model \"%s\"  fw \"%s\"\n",
           g_nvme.vid, g_nvme.ssvid, g_nvme.mn, g_nvme.fr);
    printf("  MDTS      : %u (max transfer %u bytes%s)\n", g_nvme.mdts,
           max_xfer, g_nvme.mdts ? "" : ", no limit");
    printf("  SQES/CQES : 0x%02x/0x%02x (SQ min %u max %u, CQ min %u max %u bytes)\n",
           g_nvme.sqes, g_nvme.cqes,
           1u << (g_nvme.sqes & 0xf), 1u << (g_nvme.sqes >> 4),
           1u << (g_nvme.cqes & 0xf), 1u << (g_nvme.cqes >> 4));
    printf("  NN        : %u namespaces\n", g_nvme.nn);
    printf("  MAXCMD    : %u\n", g_nvme.maxcmd);
    u32 vwc_flush = (g_nvme.vwc & NVME_VWC_FLUSH_NSID_MASK) >> 1;
    printf("  VWC       : 0x%02x (%s; Flush NSID FFFFFFFFh=%s)\n", g_nvme.vwc,
           (g_nvme.vwc & NVME_VWC_PRESENT) ?
               "volatile write cache present" : "no VWC",
           vwc_flush == 3 ? "supported" :
           vwc_flush == 2 ? "not supported" : "not indicated");
    printf("  AWUN/AWUPF: %u/%u (0-based atomic write unit, %u/%u LBAs)\n",
           g_nvme.awun, g_nvme.awupf, g_nvme.awun + 1u, g_nvme.awupf + 1u);
    printf("  SGLS      : 0x%08x  driver ioq mode: %s\n",
           g_nvme.sgls, nvme_sgl_mode_str(g_nvme.sgl_mode));
    printf("    NVM SGL : %02ub (%s)\n",
           nvme_sgl_nvm_mode(),
           nvme_sgl_nvm_mode() == NVME_SGLS_NVM_SUPPORTED ?
               "SGLs supported, no alignment/granularity requirement" :
           nvme_sgl_nvm_mode() == NVME_SGLS_NVM_DWORD_ALIGNED ?
               "SGLs supported, dword alignment/granularity requirement" :
           nvme_sgl_nvm_mode() == NVME_SGLS_NVM_NONE ?
               "SGLs not supported" : "reserved");
    printf("    Keyed   : %u (%s)\n",
           (g_nvme.sgls & NVME_SGLS_KEYED_SGL) ? 1u : 0u,
           (g_nvme.sgls & NVME_SGLS_KEYED_SGL) ?
               "Keyed SGL Data Block supported" : "not supported");
    printf("    BitBucket: %u (%s)\n",
           (g_nvme.sgls & NVME_SGLS_BITBUCKET) ? 1u : 0u,
           (g_nvme.sgls & NVME_SGLS_BITBUCKET) ?
               "SGL Bit Bucket supported" : "SGL Bit Bucket not supported");
    printf("    Other   : meta-byte-aligned=%u sgl-len-larger=%u mptr-sgl-qword=%u "
           "addr-offset=%u transport-db=%u\n",
           (g_nvme.sgls & NVME_SGLS_METADATA_BYTE_ALIGNED) ? 1u : 0u,
           (g_nvme.sgls & NVME_SGLS_SGL_LEN_LARGER) ? 1u : 0u,
           (g_nvme.sgls & NVME_SGLS_MPTR_SGL_QWORD) ? 1u : 0u,
           (g_nvme.sgls & NVME_SGLS_ADDR_OFFSET) ? 1u : 0u,
           (g_nvme.sgls & NVME_SGLS_TRANSPORT_DB) ? 1u : 0u);
    print_bit_list("ONCS", g_nvme.oncs & 0xffu, oncs_names, 8);
    if (g_nvme.oncs & NVME_ONCS_RESERVED_MASK) {
        printf("  %-10s: 0x%04x (reserved bits set)\n",
               "ONCS rsvd", g_nvme.oncs & NVME_ONCS_RESERVED_MASK);
    }
    printf("  FUSES     : 0x%04x  Compare+Write fused: %s\n", g_nvme.fuses,
           (g_nvme.fuses & NVME_FUSES_COMPARE_WRITE) ?
               "supported" : "not supported");
    printf("  FNA       : 0x%02x  format=%s, secure-erase=%s, crypto-erase=%s\n",
           g_nvme.fna,
           (g_nvme.fna & NVME_FNA_FORMAT_ALL_NS) ?
               "all namespaces" : "per namespace",
           (g_nvme.fna & NVME_FNA_SECURE_ERASE_ALL_NS) ?
               "all namespaces" : "per namespace",
           (g_nvme.fna & NVME_FNA_CRYPTO_ERASE) ?
               "supported" : "not supported");
    print_bit_list("OACS", g_nvme.oacs & 0x3ffu, oacs_names, 10);
    if (g_nvme.oacs & ~0x3ffu) {
        printf("  %-10s: 0x%04x (reserved bits set)\n",
               "OACS rsvd", g_nvme.oacs & ~0x3ffu);
    }
    print_bit_list("LPA", g_nvme.lpa & 0x1fu, lpa_names, 5);
    if (g_nvme.lpa & ~0x1fu) {
        printf("  %-10s: 0x%02x (reserved bits set)\n",
               "LPA rsvd", g_nvme.lpa & ~0x1fu);
    }
    printf("  ELPE: %u  FRMW: 0x%02x (slots=%u, slot1_ro=%u, no_reset=%u)\n",
           g_nvme.elpe, g_nvme.frmw,
           (g_nvme.frmw >> 1) & 0x7u,
           g_nvme.frmw & 1u,
           (g_nvme.frmw >> 4) & 1u);
}

static void show_ns_caps(void)
{
    printf("Namespace 1 capabilities:\n");
    printf("  NSZE/NCAP/NUSE : %llu / %llu / %llu blocks\n",
           (u64)g_nvme.nsze, (u64)g_nvme.ncap, (u64)g_nvme.nuse);
    printf("  LBA size       : %u bytes (lbaf %u, lbads %u, flbas 0x%02x, nlbaf %u)\n",
           g_nvme.lba_size, g_nvme.lbaf_idx, g_nvme.lbads,
           g_nvme.flbas, g_nvme.nlbaf);
}

static void show_supported_commands(void)
{
    /* The Commands Supported and Effects log page is 4096 bytes:
     * 256 Admin + 256 I/O dwords followed by reserved bytes. */
    static u8 effects[4096] __attribute__((aligned(4096)));
    memset(effects, 0, sizeof(effects));
    int rc = nvme_get_log_page(0xffffffffu, 0x05, 1023, effects);
    if (rc) {
        printf("Commands Supported & Effects log (0x05): unavailable"
               " (rc=%d status=0x%04x %s)\n",
               rc, g_nvme.last_status,
               nvme_status_str(g_nvme.last_status));
        return;
    }
    u32 *eff = (u32 *)effects;
    printf("Supported Admin commands (log 0x05):\n");
    for (u32 op = 0; op < 256; ++op) {
        u32 e = eff[op];
        if (e & 1u) {
            u32 cse = (e >> 16) & 7u;
            printf("  0x%02x %-32s%s%s%s%s%s\n", op, adm_opcode_name((u8)op),
                   (e & 2u) ? " [LBCC]" : "",
                   (e & 4u) ? " [NCC]" : "",
                   (e & 8u) ? " [NIC]" : "",
                   (e & 16u) ? " [CCC]" : "",
                   cse ? " [CSE]" : "");
        }
    }
    printf("Supported I/O commands (log 0x05):\n");
    for (u32 op = 0; op < 256; ++op) {
        u32 e = eff[256 + op];
        if (e & 1u) {
            u32 cse = (e >> 16) & 7u;
            printf("  0x%02x %-32s%s%s%s%s%s\n", op, io_opcode_name((u8)op),
                   (e & 2u) ? " [LBCC]" : "",
                   (e & 4u) ? " [NCC]" : "",
                   (e & 8u) ? " [NIC]" : "",
                   (e & 16u) ? " [CCC]" : "",
                   cse ? " [CSE]" : "");
        }
    }
}

void nvme_show_caps(void)
{
    if (!g_nvme.present) {
        printf("nvme: no controller present\n");
        return;
    }

    u32 cap_lo = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_CAP);
    u32 cap_hi = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_CAP + 4);
    u32 vs = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_VS);
    u32 cc = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_CC);
    u32 csts = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_CSTS);

    printf("================ NVMe capabilities ================\n");
    printf("PCI      : %04x:%04x at 0x%08x, BAR0 0x%08x, MSI-X %s (admin irq %u vec0, io irq %u vec1)\n",
           g_nvme.vid, g_nvme.ssvid, g_nvme.pci_base, g_nvme.bar0,
           g_nvme.use_msix ? "enabled" : "disabled",
           g_nvme.admin_irq_no, g_nvme.io_irq_no);
    printf("VS       : 0x%08x (%u.%u.%u)\n", vs,
           (vs >> 16) & 0xffff, (vs >> 8) & 0xff, vs & 0xff);

    show_cap_reg(cap_lo, cap_hi);
    show_cc_reg(cc, csts);
    show_identify_caps();
    show_ns_caps();
    show_supported_commands();
    printf("===================================================\n");
}
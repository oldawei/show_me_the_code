#include <string.h>
#include <stdlib.h>
#include "riscv.h"
#include "printf/printf.h"
#include "cli.h"
#include "nvme.h"

#define NVME_CLI_IO_MAX   (64u * 1024u)

/* max blocks that fit in the CLI I/O buffer for the active LBA size */
static u32 cli_max_lba(void)
{
    if (g_nvme.lba_size == 0) {
        return 0;
    }
    return NVME_CLI_IO_MAX / g_nvme.lba_size;
}

/* convert a block count to bytes for the active LBA size, 0 if too large */
static u32 cli_io_bytes(u64 nlb)
{
    u64 bytes = nlb * (u64)g_nvme.lba_size;
    if (bytes > NVME_CLI_IO_MAX) {
        return 0;
    }
    return (u32)bytes;
}

static u8 gs_id_buf[4096] __attribute__((aligned(4096)));
static u8 gs_io_buf[NVME_CLI_IO_MAX] __attribute__((aligned(4096)));
static u8 gs_log_buf[4096] __attribute__((aligned(4096)));

static int parse_u64(const char *s, u64 *out)
{
    char *end = NULL;
    if (!s || !*s) {
        return -1;
    }
    u64 v = (u64)strtoull(s, &end, 0);
    if (end == s || (end && *end != '\0')) {
        return -1;
    }
    *out = v;
    return 0;
}

static int nvme_cmd_list(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (!g_nvme.present) {
        printf("No NVMe devices found\n");
        return -1;
    }
    printf("Node\tGeneric\tNamespace\tUsage\tFormat\tFirmware\tModel\tSerial\n");
    printf("/dev/nvme0\t%04x:%04x\t1\t%llu/%llu\t%u B\t%s\t%.40s\t%.20s\n",
           g_nvme.vid, g_nvme.ssvid,
           (u64)g_nvme.nuse, (u64)g_nvme.nsze,
           g_nvme.lba_size, g_nvme.fr, g_nvme.mn, g_nvme.sn);
    return 0;
}

static int nvme_cmd_id_ctrl(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    struct nvme_id_ctrl *id = (struct nvme_id_ctrl *)gs_id_buf;
    memset(gs_id_buf, 0, sizeof(gs_id_buf));
    int rc = nvme_identify_ctrl(id);
    if (rc) {
        printf("id-ctrl: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    char sn[21], mn[41], fr[9];
    memcpy(sn, id->sn, 20); sn[20] = 0;
    memcpy(mn, id->mn, 40); mn[40] = 0;
    memcpy(fr, id->fr, 8); fr[8] = 0;
    printf("vid     : 0x%04x\n", id->vid);
    printf("ssvid   : 0x%04x\n", id->ssvid);
    printf("sn      : %s\n", sn);
    printf("mn      : %s\n", mn);
    printf("fr      : %s\n", fr);
    printf("rab     : %u\n", id->rab);
    printf("ieee    : %02x%02x%02x\n", id->ieee[0], id->ieee[1], id->ieee[2]);
    printf("cmic    : 0x%02x\n", id->cmic);
    printf("mdts    : %u (max transfer %u bytes)\n", id->mdts,
           nvme_mdts_bytes());
    printf("cntlid  : 0x%04x\n", id->cntlid);
    printf("ver     : 0x%08x\n", id->ver);
    printf("oacs    : 0x%04x\n", id->oacs);
    printf("acl     : %u\n", id->acl);
    printf("aerl    : %u\n", id->aerl);
    printf("frmw    : 0x%02x\n", id->frmw);
    printf("lpa     : 0x%02x\n", id->lpa);
    printf("elpe    : %u\n", id->elpe);
    printf("npss    : %u\n", id->npss);
    printf("avscc   : 0x%02x\n", id->avscc);
    printf("apsta   : 0x%02x\n", id->apsta);
    printf("wctemp  : %u K\n", id->wctemp);
    printf("cctemp  : %u K\n", id->cctemp);
    printf("sqes    : 0x%02x (min %u, max %u)\n", id->sqes,
           id->sqes & 0xf, id->sqes >> 4);
    printf("cqes    : 0x%02x (min %u, max %u)\n", id->cqes,
           id->cqes & 0xf, id->cqes >> 4);
    printf("maxcmd  : %u\n", id->maxcmd);
    printf("nn      : %u\n", id->nn);
    printf("oncs    : 0x%04x (compare=%u wr_uncor=%u dsm=%u write_zeroes=%u "
           "save_select=%u reservations=%u timestamp=%u verify=%u)\n",
           id->oncs,
           (id->oncs & NVME_ONCS_COMPARE) ? 1u : 0u,
           (id->oncs & NVME_ONCS_WRITE_UNCOR) ? 1u : 0u,
           (id->oncs & NVME_ONCS_DSM) ? 1u : 0u,
           (id->oncs & NVME_ONCS_WRITE_ZEROES) ? 1u : 0u,
           (id->oncs & NVME_ONCS_SAVE_SELECT) ? 1u : 0u,
           (id->oncs & NVME_ONCS_RESERVATIONS) ? 1u : 0u,
           (id->oncs & NVME_ONCS_TIMESTAMP) ? 1u : 0u,
           (id->oncs & NVME_ONCS_VERIFY) ? 1u : 0u);
    if (id->oncs & NVME_ONCS_RESERVED_MASK) {
        printf("          reserved bits: 0x%04x\n",
               id->oncs & NVME_ONCS_RESERVED_MASK);
    }
    printf("fuses   : 0x%04x (compare_write=%u)\n", id->fuses,
           (id->fuses & NVME_FUSES_COMPARE_WRITE) ? 1u : 0u);
    printf("fna     : 0x%02x (format_all_ns=%u secure_erase_all_ns=%u "
           "crypto_erase=%u)\n", id->fna,
           (id->fna & NVME_FNA_FORMAT_ALL_NS) ? 1u : 0u,
           (id->fna & NVME_FNA_SECURE_ERASE_ALL_NS) ? 1u : 0u,
           (id->fna & NVME_FNA_CRYPTO_ERASE) ? 1u : 0u);
    printf("vwc     : 0x%02x\n", id->vwc);
    printf("awun    : %u\n", id->awun);
    printf("awupf   : %u\n", id->awupf);
    printf("nvscc   : %u\n", id->nvscc);
    printf("sgls    : 0x%08x (nvm=%02ub keyed=%u bitbucket=%u mptr_sgl=%u "
           "sgl_len_larger=%u addr_offset=%u transport=%u)\n",
           id->sgls,
           id->sgls & NVME_SGLS_NVM_MASK,
           (id->sgls & NVME_SGLS_KEYED_SGL) ? 1u : 0u,
           (id->sgls & NVME_SGLS_BITBUCKET) ? 1u : 0u,
           (id->sgls & NVME_SGLS_MPTR_SGL_QWORD) ? 1u : 0u,
           (id->sgls & NVME_SGLS_SGL_LEN_LARGER) ? 1u : 0u,
           (id->sgls & NVME_SGLS_ADDR_OFFSET) ? 1u : 0u,
           (id->sgls & NVME_SGLS_TRANSPORT_DB) ? 1u : 0u);
    return 0;
}

static int nvme_cmd_id_ns(int argc, char **argv)
{
    u64 nsid = 1;
    if (argc > 1) {
        if (parse_u64(argv[1], &nsid) != 0) {
            printf("id-ns: invalid nsid\n");
            return -1;
        }
    }
    struct nvme_id_ns *id = (struct nvme_id_ns *)gs_id_buf;
    memset(gs_id_buf, 0, sizeof(gs_id_buf));
    int rc = nvme_identify_ns((u32)nsid, id);
    if (rc) {
        printf("id-ns: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("nsid      : %llu\n", nsid);
    printf("nsze      : %llu\n", (u64)id->nsze);
    printf("ncap      : %llu\n", (u64)id->ncap);
    printf("nuse      : %llu\n", (u64)id->nuse);
    printf("nsfeat    : 0x%02x\n", id->nsfeat);
    printf("nlbaf     : %u\n", id->nlbaf);
    printf("flbas     : 0x%02x\n", id->flbas);
    printf("mc        : 0x%02x\n", id->mc);
    printf("dpc       : 0x%02x\n", id->dpc);
    printf("dps       : 0x%02x\n", id->dps);
    printf("nmic      : 0x%02x\n", id->nmic);
    printf("rescap    : 0x%02x\n", id->rescap);
    printf("fpi       : 0x%02x\n", id->fpi);
    printf("dlfeat    : 0x%02x\n", id->dlfeat);
    printf("lbaf   ms      lbads   rp\n");
    for (u32 i = 0; i <= id->nlbaf && i < 16; ++i) {
        u32 lbs = id->lbaf[i].lbads;
        u32 bytes = (lbs <= 31) ? (1u << lbs) : 0;
        printf(" %u\t%u\t%u\t%u (%u B)\n", i, id->lbaf[i].ms, lbs,
               id->lbaf[i].rp, bytes);
    }
    u32 active = id->flbas & 0x0f;
    if (active <= id->nlbaf && active < 16) {
        printf("active lbaf: %u, lba size: %u bytes\n", active,
               1u << id->lbaf[active].lbads);
    }
    return 0;
}

static int nvme_cmd_list_ns(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    /* Scan nsid 1..nn and report the namespaces that identify as present. */
    u32 nn = g_nvme.nn;
    if (nn == 0 || nn > 1024) {
        nn = 64;
    }
    int found = 0;
    for (u32 nsid = 1; nsid <= nn && found < 64; ++nsid) {
        struct nvme_id_ns *id = (struct nvme_id_ns *)gs_id_buf;
        memset(gs_id_buf, 0, sizeof(gs_id_buf));
        int rc = nvme_identify_ns(nsid, id);
        if (rc != 0) {
            if (nsid == 1) {
                printf("list-ns: identify ns1 failed rc=%d status=0x%04x (%s)\n",
                       rc, g_nvme.last_status,
                       nvme_status_str(g_nvme.last_status));
                return -1;
            }
            continue;
        }
        if (id->nsze == 0) {
            continue;
        }
        u32 lbs = id->lbaf[id->flbas & 0x0f].lbads;
        if (lbs > 16) {
            lbs = 9;
        }
        printf("nsid %u: nsze %llu lba %u bytes\n", nsid,
               (u64)id->nsze, 1u << lbs);
        found++;
    }
    if (found == 0) {
        printf("list-ns: no active namespaces\n");
    }
    return 0;
}

static int nvme_cmd_caps(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (!g_nvme.present) {
        printf("caps: device not present\n");
        return -1;
    }
    nvme_show_caps();
    return 0;
}

static int nvme_cmd_show_regs(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (!g_nvme.present) {
        printf("show-regs: device not present\n");
        return -1;
    }
    u32 cap_lo = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_CAP);
    u32 cap_hi = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_CAP + 4);
    u32 vs = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_VS);
    u32 cc = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_CC);
    u32 csts = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_CSTS);
    u32 aqa = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_AQA);
    u32 asq_lo = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_ASQ);
    u32 asq_hi = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_ASQ + 4);
    u32 acq_lo = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_ACQ);
    u32 acq_hi = *(volatile u32 *)(g_nvme.bar0 + NVME_REG_ACQ + 4);
    printf("bar0     : 0x%08x\n", g_nvme.bar0);
    printf("CAP      : 0x%08x%08x\n", cap_hi, cap_lo);
    printf("  MQES   : %u\n", (cap_lo & 0xffff) + 1);
    printf("  CQR    : %u\n", (cap_lo >> 16) & 1);
    printf("  TO     : %u (units of 500ms)\n", (cap_lo >> 24) & 0xff);
    printf("  DSTRD  : %u\n", (cap_hi >> 0) & 0xf);
    printf("  NSSRS  : %u\n", (cap_hi >> 4) & 1);
    printf("  CSS    : 0x%02x\n", (cap_hi >> 5) & 0xff);
    u32 mpsmin = (cap_hi >> 16) & 0xf;
    u32 mpsmax = (cap_hi >> 20) & 0xf;
    printf("  MPSMIN : %u (page %u bytes)\n", mpsmin, 4096u << mpsmin);
    printf("  MPSMAX : %u (page %u bytes)\n", mpsmax, 4096u << mpsmax);
    printf("VS       : 0x%08x (%u.%u.%u)\n", vs, (vs >> 16) & 0xffff,
           (vs >> 8) & 0xff, vs & 0xff);
    printf("CC       : 0x%08x\n", cc);
    printf("  EN %u CSS %u MPS %u AMS %u SHN %u IOSQES %u IOCQES %u\n",
           cc & 1, (cc >> 4) & 7, (cc >> 7) & 0xf, (cc >> 11) & 7,
           (cc >> 14) & 3, (cc >> 16) & 0xf, (cc >> 20) & 0xf);
    printf("CSTS     : 0x%08x\n", csts);
    printf("  RDY %u CFS %u SHST %u\n", csts & 1, (csts >> 1) & 1,
           (csts >> 2) & 3);
    printf("AQA      : 0x%08x (asqs=%u acqs=%u)\n", aqa,
           (aqa & 0xfff) + 1, ((aqa >> 16) & 0xfff) + 1);
    printf("ASQ      : 0x%08x%08x\n", asq_hi, asq_lo);
    printf("ACQ      : 0x%08x%08x\n", acq_hi, acq_lo);
    printf("msix     : pos=0x%x enabled=%d admin_irq=%u (vec0, %u) io_irq=%u (vec1, %u) total=%u\n",
           g_nvme.msix_pos, g_nvme.use_msix,
           g_nvme.admin_irq_no, g_nvme.admin_irq_count,
           g_nvme.io_irq_no, g_nvme.io_irq_count,
           g_nvme.irq_count);
    return 0;
}

static int nvme_cmd_get_feature(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: get-feature <fid> [sel]\n");
        return -1;
    }
    u64 fid, sel = 0;
    if (parse_u64(argv[1], &fid) != 0 ||
        (argc > 2 && parse_u64(argv[2], &sel) != 0)) {
        printf("get-feature: invalid argument\n");
        return -1;
    }
    u32 val = 0;
    int rc = nvme_get_features((u32)fid, (u32)sel, &val);
    if (rc) {
        printf("get-feature: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("get-feature: fid 0x%02x = 0x%08x\n", (u32)fid, val);
    if (fid == NVME_FID_NUM_QUEUES) {
        printf("  ncqr %u nsqr %u\n", (val >> 16) & 0xffff, val & 0xffff);
    }
    return 0;
}

static int nvme_cmd_set_feature(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: set-feature <fid> <value>\n");
        return -1;
    }
    u64 fid, val;
    if (parse_u64(argv[1], &fid) != 0 || parse_u64(argv[2], &val) != 0) {
        printf("set-feature: invalid argument\n");
        return -1;
    }
    u32 out = 0;
    int rc = nvme_set_features((u32)fid, (u32)val, &out);
    if (rc) {
        printf("set-feature: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("set-feature: fid 0x%02x = 0x%08x\n", (u32)fid, (u32)val);
    return 0;
}

static int nvme_cmd_get_log(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: get-log <log_id> [numd] [nsid]\n");
        return -1;
    }
    u64 log_id, numd = 127, nsid = 0xffffffffu;
    if (parse_u64(argv[1], &log_id) != 0 ||
        (argc > 2 && parse_u64(argv[2], &numd) != 0) ||
        (argc > 3 && parse_u64(argv[3], &nsid) != 0)) {
        printf("get-log: invalid argument\n");
        return -1;
    }
    if (numd > 1023) {
        numd = 1023;    /* gs_log_buf is 4096 bytes */
    }
    memset(gs_log_buf, 0, sizeof(gs_log_buf));
    int rc = nvme_get_log_page((u32)nsid, (u32)log_id, (u32)numd, gs_log_buf);
    if (rc) {
        printf("get-log: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    u32 bytes = ((u32)numd + 1u) * 4u;
    for (u32 i = 0; i < bytes; i += 16) {
        printf("%04x: ", i);
        for (u32 j = 0; j < 16 && i + j < bytes; ++j) {
            printf("%02x ", gs_log_buf[i + j]);
        }
        printf("\n");
    }
    return 0;
}

static u64 le128_to_u64(const u8 *p)
{
    u64 v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | p[i];
    }
    return v;
}

static int nvme_cmd_smart_log(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    memset(gs_log_buf, 0, sizeof(gs_log_buf));
    int rc = nvme_get_log_page(0xffffffffu, 0x02, 127, gs_log_buf);
    if (rc) {
        printf("smart-log: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    /* SMART / Health Information log layout per NVMe 1.4c Figure 198 */
    struct {
        u8  critical_warning;           /* byte 0 */
        u16 temperature;                /* bytes 2:1 */
        u8  avail_spare;                /* byte 3 */
        u8  avail_spare_thresh;         /* byte 4 */
        u8  percent_used;               /* byte 5 */
        u8  endur_group_crit_warn;      /* byte 6 */
        u8  rsvd7[25];                  /* bytes 31:7 */
        u8  data_units_read[16];        /* bytes 47:32 */
        u8  data_units_written[16];     /* bytes 63:48 */
        u8  host_read_cmds[16];         /* bytes 79:64 */
        u8  host_write_cmds[16];        /* bytes 95:80 */
        u8  controller_busy_time[16];   /* bytes 111:96 */
        u8  power_cycles[16];           /* bytes 127:112 */
        u8  power_on_hours[16];         /* bytes 143:128 */
        u8  unsafe_shutdowns[16];       /* bytes 159:144 */
        u8  media_errors[16];           /* bytes 175:160 */
        u8  num_err_log_entries[16];    /* bytes 191:176 */
        u32 warning_temp_time;          /* bytes 195:192 */
        u32 critical_comp_time;         /* bytes 199:196 */
        u16 temp_sensor[8];             /* bytes 215:200 */
    } __attribute__((packed)) *sl = (void *)gs_log_buf;

    printf("critical_warning        : 0x%02x\n", sl->critical_warning);
    printf("temperature             : %u K (%u C)\n", sl->temperature,
           sl->temperature > 273 ? sl->temperature - 273 : 0);
    printf("avail_spare             : %u%%\n", sl->avail_spare);
    printf("spare_thresh            : %u%%\n", sl->avail_spare_thresh);
    printf("percent_used            : %u%%\n", sl->percent_used);
    printf("endur_group_crit_warn   : 0x%02x\n", sl->endur_group_crit_warn);
    printf("data_units_read         : %llu (thousands of 512B units)\n",
           le128_to_u64(sl->data_units_read));
    printf("data_units_written      : %llu (thousands of 512B units)\n",
           le128_to_u64(sl->data_units_written));
    printf("host_read_commands      : %llu\n",
           le128_to_u64(sl->host_read_cmds));
    printf("host_write_commands     : %llu\n",
           le128_to_u64(sl->host_write_cmds));
    printf("controller_busy_time    : %llu min\n",
           le128_to_u64(sl->controller_busy_time));
    printf("power_cycles            : %llu\n",
           le128_to_u64(sl->power_cycles));
    printf("power_on_hours          : %llu\n",
           le128_to_u64(sl->power_on_hours));
    printf("unsafe_shutdowns        : %llu\n",
           le128_to_u64(sl->unsafe_shutdowns));
    printf("media_errors            : %llu\n",
           le128_to_u64(sl->media_errors));
    printf("num_err_log_entries     : %llu\n",
           le128_to_u64(sl->num_err_log_entries));
    printf("warning_temp_time       : %u min\n", sl->warning_temp_time);
    printf("critical_comp_time      : %u min\n", sl->critical_comp_time);
    for (int i = 0; i < 8; ++i) {
        if (sl->temp_sensor[i]) {
            printf("temp_sensor_%d          : %u K\n", i, sl->temp_sensor[i]);
        }
    }
    return 0;
}

static int nvme_cmd_error_log(int argc, char **argv)
{
    int entries = 1;
    if (argc > 1) {
        u64 v;
        if (parse_u64(argv[1], &v) != 0 || v == 0 || v > 64) {
            printf("error-log: invalid entry count\n");
            return -1;
        }
        entries = (int)v;
    }
    u32 numd = (u32)(entries * 16) - 1;   /* 64 bytes per entry */
    memset(gs_log_buf, 0, sizeof(gs_log_buf));
    int rc = nvme_get_log_page(0xffffffffu, 0x01, numd, gs_log_buf);
    if (rc) {
        printf("error-log: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    /* Error Information Log Entry layout per NVMe 1.4c Figure 197 (64 bytes) */
    struct nvme_err_log {
        u64 error_count;            /* bytes 7:0 */
        u16 sqid;                   /* bytes 9:8 */
        u16 cid;                    /* bytes 11:10 */
        u16 status;                 /* bytes 13:12 (status field + phase) */
        u16 param_error_location;   /* bytes 15:14 */
        u64 lba;                    /* bytes 23:16 */
        u32 nsid;                   /* bytes 27:24 */
        u8  vs;                     /* byte 28 */
        u8  trtype;                 /* byte 29 */
        u16 rsvd30;                 /* bytes 31:30 */
        u64 csi;                    /* bytes 39:32 command specific info */
        u16 tsi;                    /* bytes 41:40 transport specific info */
        u8  rsvd[22];               /* bytes 63:42 */
    } __attribute__((packed));
    struct nvme_err_log *el = (void *)gs_log_buf;
    printf("latest_error_count : %llu\n", (u64)el[0].error_count);
    for (int i = 0; i < entries; ++i) {
        if ((el[i].status >> 1) == 0 && el[i].error_count == 0 && i > 0) {
            break;
        }
        printf("entry %d: sqid %u cid %u status 0x%04x (%s) lba %llu nsid %u "
               "param 0x%04x csi 0x%016llx\n",
               i, el[i].sqid, el[i].cid, el[i].status,
               nvme_status_str(el[i].status),
               (u64)el[i].lba, el[i].nsid, el[i].param_error_location,
               (u64)el[i].csi);
    }
    return 0;
}

static int nvme_cmd_write_zeroes(int argc, char **argv)
{
    u64 lba, nlb = 1, deac = 0;
    if (argc < 2 || parse_u64(argv[1], &lba) != 0 ||
        (argc > 2 && parse_u64(argv[2], &nlb) != 0) ||
        (argc > 3 && parse_u64(argv[3], &deac) != 0)) {
        printf("usage: write-zeroes <lba> [nlb] [deac]\n");
        return -1;
    }
    if (nlb == 0 || nlb > 0x10000u) {
        printf("write-zeroes: nlb out of range\n");
        return -1;
    }
    if (lba + nlb > g_nvme.nsze) {
        printf("write-zeroes: LBA %llu+%llu beyond namespace size %llu\n",
               lba, nlb, (u64)g_nvme.nsze);
        return -1;
    }
    if (!nvme_write_zeroes_supported()) {
        printf("write-zeroes: not supported by controller (oncs=0x%04x)\n",
               g_nvme.oncs);
        return -1;
    }
    int rc = nvme_write_zeroes(1, lba, (u32)nlb, deac != 0);
    if (rc) {
        printf("write-zeroes: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("write-zeroes: [lba %llu, nlb %llu, deac %u] done\n",
           lba, nlb, (u32)(deac != 0));
    return 0;
}

static int nvme_cmd_dsm(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: dsm <lba> <nlb> [idr] [idw] [ad]\n");
        return -1;
    }
    u64 lba, nlb, idr = 0, idw = 0, ad = 1;
    if (parse_u64(argv[1], &lba) != 0 ||
        parse_u64(argv[2], &nlb) != 0 ||
        (argc > 3 && parse_u64(argv[3], &idr) != 0) ||
        (argc > 4 && parse_u64(argv[4], &idw) != 0) ||
        (argc > 5 && parse_u64(argv[5], &ad) != 0)) {
        printf("dsm: invalid argument\n");
        return -1;
    }
    if (nlb == 0 || nlb > 0x10000u) {
        printf("dsm: nlb out of range\n");
        return -1;
    }
    if (lba + nlb > g_nvme.nsze) {
        printf("dsm: LBA %llu+%llu beyond namespace size %llu\n",
               lba, nlb, (u64)g_nvme.nsze);
        return -1;
    }
    if (!nvme_dsm_supported()) {
        printf("dsm: not supported by controller (oncs=0x%04x)\n", g_nvme.oncs);
        return -1;
    }
    static struct nvme_dsm_range range __attribute__((aligned(4096)));
    range.context_attrs = 0;
    range.nlb = (u32)nlb;       /* 1-based length per NVMe 1.4c */
    range.slba = lba;
    dsb();
    int rc = nvme_dataset_mgmt(1, &range, 1, (int)(ad != 0),
                               (int)(idr != 0), (int)(idw != 0), (int)(ad != 0));
    if (rc) {
        printf("dsm: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("dsm: [lba %llu, nlb %llu, idr %u, idw %u, ad %u] done\n",
           lba, nlb, (u32)(idr != 0), (u32)(idw != 0), (u32)(ad != 0));
    return 0;
}

static int nvme_cmd_flush(int argc, char **argv)
{
    u64 nsid = 1;
    if (argc > 1 && parse_u64(argv[1], &nsid) != 0) {
        printf("flush: invalid nsid\n");
        return -1;
    }
    int rc = nvme_flush((u32)nsid);
    if (rc) {
        printf("flush: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("flush: nsid %llu done\n", nsid);
    return 0;
}

static void hexdump(const u8 *buf, u32 len, u32 max_bytes)
{
    u32 n = len < max_bytes ? len : max_bytes;
    for (u32 i = 0; i < n; i += 16) {
        printf("%04x: ", i);
        for (u32 j = 0; j < 16 && i + j < n; ++j) {
            printf("%02x ", buf[i + j]);
        }
        printf("\n");
    }
}

static int nvme_cmd_read(int argc, char **argv)
{
    u64 lba, nlb = 1;
    if (argc < 2 || parse_u64(argv[1], &lba) != 0 ||
        (argc > 2 && parse_u64(argv[2], &nlb) != 0)) {
        printf("usage: read <lba> [nlb]\n");
        return -1;
    }
    if (nlb == 0 || nlb > cli_max_lba()) {
        printf("read: nlb out of range (max %u for %u-byte LBA)\n",
               cli_max_lba(), g_nvme.lba_size);
        return -1;
    }
    if (lba + nlb > g_nvme.nsze) {
        printf("read: LBA %llu+%llu beyond namespace size %llu\n",
               lba, nlb, (u64)g_nvme.nsze);
        return -1;
    }
    u32 bytes = cli_io_bytes(nlb);
    memset(gs_io_buf, 0, bytes);
    int rc = nvme_read(1, lba, (u32)nlb, gs_io_buf);
    if (rc) {
        printf("read: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("read: [lba %llu, nlb %llu, %u bytes]\n", lba, nlb, bytes);
    hexdump(gs_io_buf, bytes, 64);
    return 0;
}

static int nvme_cmd_write(int argc, char **argv)
{
    u64 lba, nlb = 1, pattern = 0xa5;
    if (argc < 2 || parse_u64(argv[1], &lba) != 0 ||
        (argc > 2 && parse_u64(argv[2], &nlb) != 0) ||
        (argc > 3 && parse_u64(argv[3], &pattern) != 0)) {
        printf("usage: write <lba> [nlb] [pattern]\n");
        return -1;
    }
    if (nlb == 0 || nlb > cli_max_lba()) {
        printf("write: nlb out of range (max %u for %u-byte LBA)\n",
               cli_max_lba(), g_nvme.lba_size);
        return -1;
    }
    if (lba + nlb > g_nvme.nsze) {
        printf("write: LBA %llu+%llu beyond namespace size %llu\n",
               lba, nlb, (u64)g_nvme.nsze);
        return -1;
    }
    u32 bytes = cli_io_bytes(nlb);
    for (u32 i = 0; i < bytes; ++i) {
        gs_io_buf[i] = (u8)(pattern + i);
    }
    int rc = nvme_write(1, lba, (u32)nlb, gs_io_buf);
    if (rc) {
        printf("write: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("write: [lba %llu, nlb %llu, %u bytes, pattern 0x%02x] done\n",
           lba, nlb, bytes, (u32)(pattern & 0xff));
    return 0;
}

static int nvme_cmd_admin_passthru(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: admin-passthru <opcode> [nsid] [cdw10..cdw15] [data_len]\n");
        return -1;
    }
    u64 vals[8] = { 0 };
    for (int i = 1; i < argc && i <= 8; ++i) {
        if (parse_u64(argv[i], &vals[i - 1]) != 0) {
            printf("admin-passthru: invalid argument '%s'\n", argv[i]);
            return -1;
        }
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = (u8)vals[0];
    sqe.nsid = (u32)vals[1];
    sqe.cdw10 = (u32)vals[2];
    sqe.cdw11 = (u32)vals[3];
    sqe.cdw12 = (u32)vals[4];
    sqe.cdw13 = (u32)vals[5];
    sqe.cdw14 = (u32)vals[6];
    sqe.cdw15 = (u32)vals[7];
    /* data_len is the optional 9th argument */
    u64 data_len = 0;
    if (argc > 9 && parse_u64(argv[9], &data_len) != 0) {
        printf("admin-passthru: invalid data_len\n");
        return -1;
    }
    if (data_len > sizeof(gs_log_buf)) {
        printf("admin-passthru: data_len too large (max %u)\n",
               (u32)sizeof(gs_log_buf));
        return -1;
    }
    memset(gs_log_buf, 0, sizeof(gs_log_buf));
    u32 result = 0;
    int rc = nvme_admin_passthrough(&sqe, data_len ? gs_log_buf : NULL,
                                    (u32)data_len, &result);
    if (rc) {
        printf("admin-passthru: opcode 0x%02x failed rc=%d status=0x%04x (%s)\n",
               sqe.opcode, rc, g_nvme.last_status,
               nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("admin-passthru: opcode 0x%02x success, result 0x%08x\n",
           sqe.opcode, result);
    if (data_len) {
        hexdump(gs_log_buf, (u32)data_len,
                (u32)(data_len < 256 ? data_len : 256));
    }
    return 0;
}

static int nvme_cmd_io_passthru(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: io-passthru <opcode> <nsid> <lba> [nlb] [data_len]\n");
        return -1;
    }
    u64 opcode, nsid, lba, nlb = 0, data_len = 0;
    if (parse_u64(argv[1], &opcode) != 0 ||
        parse_u64(argv[2], &nsid) != 0 ||
        parse_u64(argv[3], &lba) != 0 ||
        (argc > 4 && parse_u64(argv[4], &nlb) != 0) ||
        (argc > 5 && parse_u64(argv[5], &data_len) != 0)) {
        printf("io-passthru: invalid argument\n");
        return -1;
    }
    if (data_len > sizeof(gs_io_buf)) {
        printf("io-passthru: data_len too large\n");
        return -1;
    }
    memset(gs_io_buf, 0, (u32)data_len);
    u32 result = 0;
    int rc = nvme_io_passthrough((u32)nsid, (u8)opcode, lba, (u16)nlb,
                                 data_len ? gs_io_buf : NULL,
                                 (u32)data_len, &result);
    if (rc) {
        printf("io-passthru: opcode 0x%02x failed rc=%d status=0x%04x (%s)\n",
               (u32)opcode, rc, g_nvme.last_status,
               nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("io-passthru: opcode 0x%02x success, result 0x%08x\n",
           (u32)opcode, result);
    if (data_len) {
        hexdump(gs_io_buf, (u32)data_len,
                (u32)(data_len < 256 ? data_len : 256));
    }
    return 0;
}

static int nvme_cmd_reset(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("reset: shutting down and re-initialising controller\n");
    nvme_shutdown();
    int rc = nvme_init();
    if (rc) {
        printf("reset: failed rc=%d\n", rc);
        return -1;
    }
    printf("reset: done\n");
    return 0;
}

static int nvme_cmd_format(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: format <lba_size> [ses]\n");
        printf("  lba_size: 512 or 4096 (must be a format offered by the namespace)\n");
        printf("  ses     : 0=no secure erase, 1=user data erase, 2=crypto erase\n");
        return -1;
    }
    u64 lbs, ses = 0;
    if (parse_u64(argv[1], &lbs) != 0 ||
        (argc > 2 && parse_u64(argv[2], &ses) != 0)) {
        printf("format: invalid argument\n");
        return -1;
    }
    if (lbs != 512 && lbs != 1024 && lbs != 2048 && lbs != 4096) {
        printf("format: unsupported lba_size %llu\n", lbs);
        return -1;
    }
    if (ses > 2) {
        printf("format: invalid ses %llu\n", ses);
        return -1;
    }
    if (ses == 2 && !nvme_crypto_erase_supported()) {
        printf("format: crypto erase (ses=2) not supported (fna=0x%02x)\n",
               g_nvme.fna);
        return -1;
    }
    if (ses && (g_nvme.fna & NVME_FNA_SECURE_ERASE_ALL_NS)) {
        printf("format: note: secure erase applies to all namespaces (fna bit1)\n");
    }
    int lbaf = nvme_lbaf_for_size((u32)lbs);
    if (lbaf < 0) {
        printf("format: namespace offers no %u-byte LBA format\n", (u32)lbs);
        return -1;
    }
    printf("format: nsid 1 lbaf %d (%u-byte LBA), ses %llu ...\n",
           lbaf, (u32)lbs, ses);
    int rc = nvme_format_nvm(1, (u32)lbaf, 0, 0, (u32)ses);
    if (rc) {
        printf("format: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("format: done, active LBA size is now %u bytes\n",
           g_nvme.lba_size);
    return 0;
}

static int nvme_cmd_sgl(int argc, char **argv)
{
    if (argc < 2) {
        printf("sgl mode: %s (supported=%d nvm=%02ub keyed=%d bitbucket=%d)\n",
               nvme_sgl_mode_str(nvme_get_sgl_mode()),
               nvme_sgl_supported(),
               nvme_sgl_nvm_mode(),
               nvme_sgl_keyed_supported(),
               nvme_sgl_bitbucket_supported());
        printf("usage: sgl <off|single|segment>\n");
        return 0;
    }
    int mode;
    if (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "prp") == 0) {
        mode = NVME_SGL_OFF;
    } else if (strcmp(argv[1], "single") == 0) {
        mode = NVME_SGL_SINGLE;
    } else if (strcmp(argv[1], "segment") == 0) {
        mode = NVME_SGL_SEGMENT;
    } else {
        printf("sgl: unknown mode '%s' (off|single|segment)\n", argv[1]);
        return -1;
    }
    int rc = nvme_set_sgl_mode(mode);
    if (rc) {
        printf("sgl: cannot select %s (rc=%d, sgls=0x%08x)\n",
               argv[1], rc, g_nvme.sgls);
        return -1;
    }
    printf("sgl mode set to %s\n", nvme_sgl_mode_str(mode));
    return 0;
}

static int nvme_cmd_selftest(int argc, char **argv)
{
    u64 nsid = 1;
    if (argc > 1 && parse_u64(argv[1], &nsid) != 0) {
        printf("selftest: invalid nsid\n");
        return -1;
    }
    struct nvme_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_ADM_DEV_SELF_TEST;
    sqe.nsid = (u32)nsid;
    sqe.cdw10 = 1;  /* start short self-test */
    int rc = nvme_admin_passthrough(&sqe, NULL, 0, NULL);
    if (rc) {
        printf("selftest: failed rc=%d status=0x%04x (%s)\n",
               rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
        return -1;
    }
    printf("selftest: started on nsid %llu\n", nsid);
    return 0;
}

static const struct cli_command gs_nvme_cli_cmds[] = {
    { "list",          "list NVMe controllers and namespaces", nvme_cmd_list },
    { "id-ctrl",       "identify controller", nvme_cmd_id_ctrl },
    { "id-ns",         "identify namespace [nsid=1]", nvme_cmd_id_ns },
    { "list-ns",       "list active namespaces", nvme_cmd_list_ns },
    { "caps",          "show controller capabilities and supported commands",
                        nvme_cmd_caps },
    { "show-regs",     "show controller registers", nvme_cmd_show_regs },
    { "get-feature",   "get-feature <fid> [sel]", nvme_cmd_get_feature },
    { "set-feature",   "set-feature <fid> <value>", nvme_cmd_set_feature },
    { "get-log",       "get-log <log_id> [numd] [nsid]", nvme_cmd_get_log },
    { "smart-log",     "show SMART / health log", nvme_cmd_smart_log },
    { "error-log",     "show error log [entries]", nvme_cmd_error_log },
    { "read",          "read <lba> [nlb]", nvme_cmd_read },
    { "write",         "write <lba> [nlb] [pattern]", nvme_cmd_write },
    { "flush",         "flush [nsid]", nvme_cmd_flush },
    { "write-zeroes",  "write-zeroes <lba> [nlb] [deac] zero logical blocks",
                        nvme_cmd_write_zeroes },
    { "dsm",           "dsm <lba> <nlb> [idr] [idw] [ad] dataset management/deallocate",
                        nvme_cmd_dsm },
    { "sgl",           "sgl [off|single|segment] show or select I/O SGL mode",
                        nvme_cmd_sgl },
    { "format",        "format <lba_size> [ses] format namespace (512/4096 LBA)",
                        nvme_cmd_format },
    { "admin-passthru","admin-passthru <opcode> [nsid] [cdw10..15] [data_len]",
                        nvme_cmd_admin_passthru },
    { "io-passthru",   "io-passthru <opcode> <nsid> <lba> [nlb] [data_len]",
                        nvme_cmd_io_passthru },
    { "reset",         "shutdown and re-init the controller", nvme_cmd_reset },
    { "selftest",      "start device self-test [nsid]", nvme_cmd_selftest },
};

void nvme_cli_init(void)
{
    for (unsigned i = 0;
         i < sizeof(gs_nvme_cli_cmds) / sizeof(gs_nvme_cli_cmds[0]); ++i) {
        cli_register(&gs_nvme_cli_cmds[i]);
    }
}
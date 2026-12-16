#include "riscv.h"
#include "riscv-virt.h"
#include "printf/printf.h"
#include "aplic.h"
#include "imsic.h"
#include "aclint_mtimer.h"
#include "nvme.h"
#include "cli.h"

void nvme_cli_init(void);

int main(void)
{
    plt_virt_init();

    printf(">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>\n");
    printf("  s038 NVMe CLI demo\n");
    printf("  hartid is: %lu\n", cpuid());
    printf("<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<\n");

    /* 100ms timer tick drives cli_tick() from the trap handler */
    aclint_add_mtimecmp(D_CLOCK_RATE / 10, 0);

    nvme_cli_init();

    int rc = nvme_init();
    if (rc) {
        printf("nvme: init failed rc=%d\n", rc);
    } else {
        /* dump controller capabilities before running the self-test */
        nvme_show_caps();

        /* run basic NVMe tests first and only enter the CLI on success */
        rc = nvme_selftest();
        if (rc) {
            printf("nvme-selftest: failed rc=%d, CLI not started\n", rc);
            while (1) {
                ;
            }
        }
    }

    cli_init();

    while (1) {
        cli_poll();
    }
    return 0;
}
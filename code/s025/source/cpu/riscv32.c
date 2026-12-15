#include "riscv.h"
#include "riscv32.h"
#include "ns16550.h"
#include "printf/printf.h"
#include "aplic.h"
#include "imsic.h"
#include "aclint_mtimer.h"

u32 g_sys_tick = 0;

u32 handle_trap(u32 mcause, u32 mepc)
{
	int is_interrupt = mcause & 0x80000000;

	//printf("mcause: 0x%08x\n", mcause);
	//printf("mepc: 0x%08x\n", mepc);
	//printf("is_interrupt: 0x%08x\n", is_interrupt);

	mcause = mcause & 0xFF;
	if (is_interrupt) {
		switch (mcause) {
		case IRQ_S_SOFT: // s-mode soft
			//aclint_clr_ssip(); // clear soft isr
            printf("ssoft isr: mcause %d\n", mcause);
			break;

        case IRQ_M_SOFT: // soft
			//aclint_set_msip(0, 0); // clear soft isr
            printf("msoft isr: mcause %d\n", mcause);
			break;

		case IRQ_M_TIMER: // mtime
			aclint_add_mtimecmp(D_CLOCK_RATE, 0);
            ++g_sys_tick;
			// test only
			if ((g_sys_tick & 3) == 0)
				imsic_ipi_send(APLIC_SUPERVISOR, 0);
			// debug only
            printf("mtime: %d\n", g_sys_tick);
			break;

		case IRQ_M_EXT: // external
			handle_external_trap(APLIC_MACHINE);
			break;

		case IRQ_S_EXT: // external
			handle_external_trap(APLIC_SUPERVISOR);
			break;

		default:
			printf("unknow isr: %d\n", mcause);
			break;
		}
	} else {
        printf("exception:\n");
        printf("mcause: 0x%08x\n", mcause);
        printf("mepc: 0x%08x\n", mepc);
		while(1);
    }

	//printf("mret");
	return is_interrupt ? mepc : (mepc + 4);
}

/*
 * External interrupt dispatch table, indexed by the interrupt id handed out
 * by the IMSIC (direct APLIC ids and MSI-X ids share the same namespace).
 * Drivers register their own handler instead of extending a hard-coded
 * if/else chain in the trap core.
 */
#define EXT_IRQ_NUM     256
static trap_handler_fn gs_ext_isr[EXT_IRQ_NUM] = { 0 };

int set_ext_handler(trap_handler_fn handler, int irq)
{
	if (irq <= 0 || irq >= EXT_IRQ_NUM) {
		return -1;
	}
	gs_ext_isr[irq] = handler;
	return 0;
}

void set_msix_handler(trap_handler_fn handler, int irq)
{
	(void)set_ext_handler(handler, irq);
}

void handle_external_trap(int mode)
{
	int irq = imsic_get_irq(mode);
	//printf("mode %d, irq: %d\n", mode, irq);
	if (irq <= 0) {
		return;
	}
	if (irq >= EXT_IRQ_NUM) {
		printf("unknow external isr: %d\n", irq);
		return;
	}

	trap_handler_fn handler = gs_ext_isr[irq];
	if (handler) {
		handler(irq);
		return;
	}

	// interrupts that are not owned by a driver yet
	if (irq == APLIC_UART0_IRQ) {
		UartIsr();
	} else if (irq == APLIC_IPI0_IRQ) {
		printf("ipi: %d\n", irq);
	} else {
		printf("unknow external isr: %d\n", irq);
	}
}

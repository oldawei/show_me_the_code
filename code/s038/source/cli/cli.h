#ifndef CLI_H_
#define CLI_H_

#include "types.h"

/* Command-line interpreter built on the 16550 UART character FIFO. */
void cli_init(void);
void cli_poll(void);
/* Called from the UART receive interrupt: queue one received byte. */
void cli_rx_byte(u8 c);
/* Called from the trap loop on the timer tick: feeds a buffered line. */
void cli_tick(void);

typedef int (*cli_cmd_fn)(int argc, char **argv);

struct cli_command {
    const char *name;
    const char *help;
    cli_cmd_fn fn;
};

void cli_register(const struct cli_command *cmd);

#endif /* CLI_H_ */
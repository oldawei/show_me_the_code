#include <string.h>
#include <stdlib.h>
#include "types.h"
#include "riscv.h"
#include "ns16550.h"
#include "printf/printf.h"
#include "cli.h"

#define CLI_LINE_MAX    160
#define CLI_MAX_ARGS    16
#define CLI_RX_RING     128
#define CLI_MAX_CMDS    32

static char gs_line[CLI_LINE_MAX];
static int  gs_line_len = 0;
static int  gs_ready = 0;

static const struct cli_command *gs_cmds[CLI_MAX_CMDS];
static int gs_cmd_count = 0;

static volatile u8 gs_rx_ring[CLI_RX_RING];
static volatile u32 gs_rx_head = 0;
static volatile u32 gs_rx_tail = 0;
static volatile u32 gs_rx_count = 0;

static int gs_last_was_cr = 0;

void cli_rx_byte(u8 c)
{
    if (gs_rx_count >= CLI_RX_RING) {
        return;     /* drop when the console cannot keep up */
    }
    gs_rx_ring[gs_rx_head] = c;
    gs_rx_head = (gs_rx_head + 1) % CLI_RX_RING;
    gs_rx_count++;
}

static int cli_getc(void)
{
    if (gs_rx_count == 0) {
        return -1;
    }
    u8 c = gs_rx_ring[gs_rx_tail];
    gs_rx_tail = (gs_rx_tail + 1) % CLI_RX_RING;
    gs_rx_count--;
    return c;
}

static void cli_prompt(void)
{
    printf("nvme> ");
}

static void cli_usage_all(void)
{
    printf("Commands:\n");
    for (int i = 0; i < gs_cmd_count; ++i) {
        printf("  %-28s %s\n", gs_cmds[i]->name,
               gs_cmds[i]->help ? gs_cmds[i]->help : "");
    }
}

void cli_register(const struct cli_command *cmd)
{
    if (!cmd || !cmd->name || !cmd->fn) {
        return;
    }
    if (gs_cmd_count >= CLI_MAX_CMDS) {
        printf("cli: command table full\n");
        return;
    }
    gs_cmds[gs_cmd_count++] = cmd;
}

static int cli_cmd_help(int argc, char **argv);

static const struct cli_command gs_help_cmd = {
    "help", "list available commands or show one command's help", cli_cmd_help
};

static int cli_cmd_help(int argc, char **argv)
{
    if (argc == 1) {
        cli_usage_all();
        return 0;
    }
    for (int i = 0; i < gs_cmd_count; ++i) {
        if (strcmp(gs_cmds[i]->name, argv[1]) == 0) {
            printf("%s: %s\n", gs_cmds[i]->name,
                   gs_cmds[i]->help ? gs_cmds[i]->help : "");
            return 0;
        }
    }
    printf("help: unknown command '%s'\n", argv[1]);
    return -1;
}

/* Split a line in place on whitespace; returns argc. */
static int cli_parse(char *line, char **argv, int max_args)
{
    int argc = 0;
    char *p = line;
    while (*p && argc < max_args) {
        while (*p == ' ' || *p == '\t') {
            ++p;
        }
        if (!*p) {
            break;
        }
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t') {
            ++p;
        }
        if (*p) {
            *p++ = '\0';
        }
    }
    return argc;
}

static void cli_run_line(char *line)
{
    char *argv[CLI_MAX_ARGS];
    int argc = cli_parse(line, argv, CLI_MAX_ARGS);
    if (argc == 0) {
        return;
    }
    /* dispatch order: exact match first, then prefix match */
    const struct cli_command *match = NULL;
    for (int i = 0; i < gs_cmd_count; ++i) {
        if (strcmp(gs_cmds[i]->name, argv[0]) == 0) {
            match = gs_cmds[i];
            break;
        }
    }
    if (!match) {
        for (int i = 0; i < gs_cmd_count; ++i) {
            size_t n = strlen(argv[0]);
            if (strncmp(gs_cmds[i]->name, argv[0], n) == 0) {
                if (match) {
                    printf("cli: ambiguous command '%s'\n", argv[0]);
                    return;
                }
                match = gs_cmds[i];
            }
        }
    }
    if (!match) {
        printf("cli: unknown command '%s' (try 'help')\n", argv[0]);
        return;
    }
    match->fn(argc, argv);
}

void cli_init(void)
{
    cli_register(&gs_help_cmd);
    gs_line_len = 0;
    gs_ready = 1;
    printf("\nnvme cli ready, type 'help' for commands\n");
    cli_prompt();
}

void cli_tick(void)
{
    if (!gs_ready) {
        /* drop input until the CLI is started (e.g. while self-test runs) */
        while (cli_getc() >= 0) {
            ;
        }
        return;
    }

    int c;
    while ((c = cli_getc()) >= 0) {
        if (c == '\r' || c == '\n') {
            if (c == '\n' && gs_last_was_cr) {
                gs_last_was_cr = 0;
                continue;
            }
            gs_last_was_cr = (c == '\r');
            UartPutc('\n');
            gs_line[gs_line_len] = 0;
            cli_run_line(gs_line);
            gs_line_len = 0;
            cli_prompt();
        } else if (c == 0x7f || c == '\b') {
            gs_last_was_cr = 0;
            if (gs_line_len > 0) {
                gs_line_len--;
                /* erase last character on the terminal */
                UartPutc('\b');
                UartPutc(' ');
                UartPutc('\b');
            }
        } else {
            gs_last_was_cr = 0;
            if (gs_line_len < CLI_LINE_MAX - 1) {
                gs_line[gs_line_len++] = (char)c;
                UartPutc(c);
            }
        }
    }
}

void cli_poll(void)
{
    cli_tick();
}
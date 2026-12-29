/* main.c - subcommand dispatch, help, version (design sec.13). */
#include "llmkit.h"
#include "crash_report.h"

#include <stdio.h>
#include <string.h>

static int usage(FILE *out) {
    fputs("usage: llmkit <command> [args]\n"
          "\n"
          "commands:\n"
          "  runner                 run a conversation: jsonl records on\n"
          "                         stdin, jsonl records on stdout\n"
          "  agent-as-tool <seed>   expose one agent conversation as an mcp\n"
          "                         tool on stdio\n"
          "  mcp-proxy <config>     expose a curated view of upstream mcp\n"
          "                         servers on stdio\n"
          "  builtin-mcp            serve the built-in generic-use mcp\n"
          "                         tools on stdio\n"
          "  call <flags>           one prompt in, one answer out: plain\n"
          "                         text on stdout\n"
          "  repl <flags>           interactive chat: type the turns, see\n"
          "                         thinking and tool calls as they happen\n"
          "  agent <flags>          the repl with the built-in mcp tools,\n"
          "                         AGENTS.md instructions, a helper\n"
          "                         subagent tool and an optional\n"
          "                         --conversation-store\n"
          "  mcp-repl <flags>       interactive tool console for one mcp\n"
          "                         server: tab-completed calls, one\n"
          "                         timing line each\n"
          "  prettyprint [file]     render a conversation jsonl with the\n"
          "                         repl's typography; stdin without a\n"
          "                         file\n"
          "  compaction [--level N] [file]\n"
          "                         compact a conversation jsonl: 1 replace tool\n"
          "                         response content, 2 drop tool records, 3 drop\n"
          "                         reasoning too; stdin without a file\n"
          "  proxy <flags>          plain-http llm endpoint that forwards\n"
          "                         to one upstream and prints the passing\n"
          "                         conversation prettyprint-style\n"
          "  acp <flags>            agent client protocol server on stdio\n"
          "                         (ndjson json-rpc): editors like zed\n"
          "                         drive llmkit as a coding agent;\n"
          "                         --session-store <dir> persists the\n"
          "                         sessions (session/load resumes them)\n"
          "  models <flags>         list the models of one endpoint:\n"
          "                         aligned columns, or --json for a\n"
          "                         normalized record per model\n"
          "  update [--yes]         check github for a newer release and\n"
          "                         install it\n"
          "  help                   show this help\n"
          "  version                show the version\n",
          out);
    return 1;
}

int cmd_help(void) {
    usage(stdout);
    return 0;
}

int cmd_version(void) {
    printf("llmkit %s\n", LLMKIT_VERSION);
    return 0;
}

int main(int argc, char **argv) {
    /* crash-report context (crash_report.c): captured before any setup
       can fail */
    g_argv0 = argc > 0 && argv[0] ? argv[0] : "llmkit";
    platform_init(); /* console codepage/VT and byte-exact pipes on windows */
    /* crash reports for every subcommand (docs/crash-report.md): cmd_builtin
       used to init this itself, now the dispatcher does it once for all */
    crash_report_init(NULL);
    http_global_init();
    if (argc < 2) return usage(stderr);
    const char *cmd = argv[1];
    if (!strcmp(cmd, "runner")) return cmd_runner(argc, argv);
    if (!strcmp(cmd, "agent-as-tool")) return cmd_agent(argc, argv);
    if (!strcmp(cmd, "mcp-proxy")) {
        if (argc != 3) return usage(stderr);
        return cmd_proxy(argv[2]);
    }
    if (!strcmp(cmd, "builtin-mcp")) {
        if (argc < 2) return usage(stderr);
        return cmd_builtin(argc, argv);
    }
    if (!strcmp(cmd, "call")) return cmd_call(argc, argv);
    if (!strcmp(cmd, "repl")) return cmd_repl(argc, argv);
    if (!strcmp(cmd, "agent")) return cmd_agent_repl(argc, argv);
    if (!strcmp(cmd, "mcp-repl")) return cmd_mcp_repl(argc, argv);
    if (!strcmp(cmd, "prettyprint")) {
        if (argc > 3) return usage(stderr);
        return cmd_prettyprint(argc == 3 ? argv[2] : NULL);
    }
    if (!strcmp(cmd, "compaction")) return cmd_compaction(argc, argv);
    if (!strcmp(cmd, "proxy")) return cmd_llmproxy(argc, argv);
    if (!strcmp(cmd, "acp")) return cmd_acp(argc, argv);
    if (!strcmp(cmd, "models")) return cmd_models(argc, argv);
    if (!strcmp(cmd, "update")) return cmd_update(argc, argv);
    if (!strcmp(cmd, "help")) return cmd_help();
    if (!strcmp(cmd, "version")) return cmd_version();
    fprintf(stderr, "llmkit: unknown command '%s'\n", cmd);
    return usage(stderr);
}

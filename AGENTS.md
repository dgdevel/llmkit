# llmkit Agents Guide

This document gives context and instructions for agents that work on the `llmkit` project.

## Project Overview
`llmkit` is a single static-purpose executable in C for LLM interaction from the shell. It provides several interfaces: a repl, a one-off call utility, an agent runner, and MCP (Model Context Protocol) proxy and server capabilities.

## Technical Stack
- Language: C (C11)
- Dependencies: `libcjson`, `libcurl`, `pthread`
- Build system: GNU Make
- Build targets: Linux (arch, debian, rhel/fedora via prebuilt packages) and Windows. Windows builds use `tools/package.sh`.

## Project Structure
- `src/`: the source code.
    - `main.c`: entry point and subcommand dispatch (runner, call, repl, agent, mcp-repl, prettyprint, proxy, models, mcp servers).
    - `engine.c`: the conversation engine (turn loop, tool calls, steering).
    - `agent.c`: the agent-as-tool runner (`llmkit agent-as-tool`). The `llmkit agent` chat lives in `repl.c`.
    - `wire_openai.c`, `wire_anthropic.c`: the LLM provider wire clients (chat completions, responses, anthropic).
    - `llmproxy.c`: `llmkit proxy`, a plain-http endpoint that forwards to one upstream LLM.
- `acp.c`: `llmkit acp`, the agent client protocol server on stdio (Zed et al): ndjson json-rpc, one engine per session, the `--bundle` agent package (no-helper agent prompt, headstart listing of the session cwd, AGENTS.md/USER.md, builtin mcp + deepwiki, skill inject), the client's `mcpServers[]` (`session/new`/`session/load`) converted into tools-record servers (`acp_mcp_entry`: shell-quoted `command`+`args`, `env` as an `env K=V` prefix, http/sse `headers` mapped; name clashes skip the entry non-fatally, a malformed entry is `-32602`), and `--session-store <dir>`: each session persists as `<dir>/<id>.jsonl` through the repl's conversation store primitives, `session/load` replays the stored conversation, `session/close` and `session/resume` complete the lifecycle.
    - `mcp.c`: the MCP client protocol implementation.
    - `proxy.c`: the `llmkit mcp-proxy` configuration pipeline and the stdio server.
    - `builtin.c` + `builtin/`: the `llmkit builtin-mcp` server. `builtin.c`
      holds the tool table and the json-rpc dispatch. `builtin/` has one file
      per tool family (`files.c`, `analyze.c`, `process.c`, `web.c`,
      `skills.c`, `now.c`, `calc.c`) plus shared helpers (`util.c`, `internal.h`).
    - `call.c`, `models.c`, `repl.c`, `mcprepl.c`, `pretty.c`: the command
      front-ends (one-off call, models listing, interactive repl, mcp
      console, transcript rendering and the `compaction` conversation filter).
    - `mdterm.c` + `vendor/md4c/`: markdown rendering for the terminal
      (LLM response text): a whole-document md4c-SAX renderer and a
      streaming line machine, styled through `style_probe`'s tty gate
      (plain bytes on pipes, colors honor NO_COLOR).
    - `editor.c` + `vendor/linenoise/`: interactive line editing behind the repl (`@` path completion, tab hooks for the model picker).
    - `platform.c`, `sse.c`, `buf.c`, `jsonl.c`: platform tty and pipes, SSE parsing, buffers, JSON Lines.
    - `plugins.c`: the `--plugin` stdio json-rpc conversation plugins (`llmkit/*` events, veto on prompts/tool calls/tool results). See `docs/plugins.md`.
    - `prompts/`: system and tool prompts. `tools/gen-prompts.sh` bundles them into the binary at build time. `system_prompts/<name>_header.txt` + `common.txt` compose one bundled text (`prompt_system_prompts_<name>`): the agent (`agent`), its `--no-helper` variant (`agent_nohelper`, used by `llmkit agent --no-helper` and by the acp sessions, which attach no helper) and the helper (`helper`).
    - `vendor/regex/`: vendored regex for Windows (MinGW) builds.
- `docs/`: record, builtin tool, ceiling, and release documentation. The design and requirements specs live at the `docs-archive` git tag.
- `examples/`: sample usage and scripts.
- `test/`: self-check tests.
- `tools/`: build, release, and packaging utilities.

## Build and Test
### Building
Run `make` to build the `llmkit` binary.
```bash
make
```

### Testing
Run the self-check test suite.
```bash
make check
```
Same with valgrind:
```bash
make check-vg
```

## Development Guidelines
- Prompt changes: edit the `.txt` files in `src/prompts/`. The build compiles them into the binary automatically.
- Code style: follow the existing C11 patterns. Use `src/buf.c` for buffer management and `src/jsonl.c` for JSON Lines processing.
- Adding tools: add new built-in tools to `src/builtin.c` and add the matching prompt definitions in `src/prompts/mcp/`.
- Skills: `skills_read` answers the raw skill text. In agent mode only (`e->skill_inject`, set by `cmd_agent_repl` and the acp sessions, passed to the helper as `--skill-inject`) `run_tool` in `src/engine.c` loads the body into the `system` record as a `<skill name="...">` block through `engine_skill_load` and answers `skill loaded`; the store persists the `system` record for that reason. The session's `/skills` command (`src/repl.c`, agent only) lists `builtin_skills_catalog()` and rides the same `engine_skill_load`.
- Automatic compaction (`--compaction-tokens <n>`, agent; the helper seed carries the same options record): after an ended model round whose reported `input_tokens` reach the limit, `engine_run_inner` (`src/engine.c`) appends the bundled ask (`src/prompts/compaction/ask.txt`) as a user record - the model must stop, report its todo list state and the resources for the current item. The next cleanly completed turn is the handoff: `tlist_compact` runs at `--compaction-level` (default 3), a `compaction` error record reports it, `e->on_compacted` fires (the repl rewrites the append-only store, `.pre-auto-compaction` backup) and the bundled resume record restarts the work.
- Cross-platform: `src/vendor/regex` serves the Windows (MinGW) builds.

# llmkit

`llmkit` is a single static-purpose executable for interacting with Large Language Models (LLMs) and Model Context Protocol (MCP) servers from the command line.

It supports cross-platform operation on **Linux**, **Windows**, and **macOS**. The engine speaks **OpenAI-compatible** and **Anthropic** protocols and implements the **Model Context Protocol (MCP)** specifications with support for multiple transports (stdio, HTTP, SSE).

## The Executable and Commands

`llmkit` provides several front-ends to interact with models and MCP servers:

| Command | Description |
|---|---|
| `agent` | AI chat with built-in MCP tools, context files, and persistent history |
| `mcp-repl` | Debugging console to test tools from a specific MCP server |
| `repl` | Standard interactive chat interface |
| `call` | One-shot prompt/response for scripts and simple questions |
| `runner` | Automation tool that processes JSONL conversation streams |
| `acp` | Agent Client Protocol server for editor integration (e.g., Zed) |
| `agent-as-tool` | Wrap an existing conversation as an MCP tool |
| `mcp-proxy` | Proxy and filter multiple upstream MCP servers. See [docs/mcp-proxy-config.md](docs/mcp-proxy-config.md) |
| `builtin-mcp` | Start the built-in MCP tools server |
| `prettyprint` | Render recorded JSONL conversations into human-readable format |
| `compaction` | Compact JSONL conversation logs by removing redundant records |
| `proxy` | HTTP LLM proxy that outputs conversation real-time to terminal |
| `models` | List available models from a given endpoint |
| `update` | Check GitHub for a newer release and install it |
| `version` | Show current version |
| `help` | Show usage information |

For prebuilt binaries for Linux (Debian, Fedora, Arch), Windows, and macOS, visit the [Releases section on GitHub](https://github.com/dgdevel/llmkit/releases).

All commands share a common set of flags - connection, model, and transport options - with per-command specifics. See [Command Line Flags](#command-line-flags).

## AI Agent (`agent`)

The `agent` command is an enhanced version of the chat designed for task completion:

- **Built-in Tools**: Includes tools for web search, file management, process execution, and skills. See [docs/builtin-mcp.md](docs/builtin-mcp.md) for full tool specifications.
- **Context Files**: Automatically reads instructions from `AGENTS.md` in the current directory and user-specific info from `.agents/USER.md` (searches current dir then home dir).
- **Persistence**: Use `--conversation-store <file>` to save your chat history and resume it later.
- **Safety**: The `--read-only` flag is available to hide file-writing tools while keeping search and read capabilities. The helper subagent inherits this restriction.

- **Subagent Control**: You can customize the `helper` subagent via `--helper-model`, `--helper-openai`, etc.

### Agent Example Session
```sh
$ llmkit agent --openai http://localhost:9931/v1 --conversation-store project.jsonl
[00:00:00] start of conversation, current working directory provided: /home/daniele/project

> what is the weather in Tokyo, and how does it compare to London?

[00:00:02] thinking

[00:00:02] tool call request web_search {"keywords":"weather in Tokyo"}

[00:00:02] [10579 tk] tool call request web_search {"keywords":"weather in London"}

[00:00:02] tool call output given, feeding to the model

[00:00:02] [10579 tk] tool call request helper {"prompt":"compare Tokyo and Lo[...]ondon weather"}

> compare Tokyo and London weather
[helper] [00:00:02] feeding prompt
[helper] [00:00:02] thinking
[helper] [00:00:02] tool call request web_search {"keywords":"weather in Rome"}
[helper] [00:00:04] tool call output given, feeding to the model
[helper] [00:00:04] [1290 tk] helper invocation replied in 0m02s
[00:00:04] helper invocation complete, total [1290 tk]

[00:00:04] [10579 tk]

Tokyo is currently sunny at 22 degrees, while London is overcast at 14 degrees. Tokyo is significantly warmer.
[00:00:06] [1290 tk] response provided in 0m06s
```

Every status line opens with the session's elapsed clock `[HH:MM:SS]`. The `[N tk]` bracket carries the token reading of the turn's last model round (input + output, the endpoint's own numbers) and shows only when usage was reported. Tool traffic collapses to a `tool call request` line per call and one `tool call output given, feeding to the model` line per reply; the standalone `[HH:MM:SS] [N tk]` line marks the model re-engaging after a tool round. The `helper` subagent mirrors its own traffic as `[helper] ...` lines. `--verbose` renders tool replies and thinking whole, and shows the session's opening directory listing as the `files_list` call it stands for.

### Agent Slash Commands

Session control commands, entered at the prompt:

| Command | Action | In `repl` |
|---|---|---|
| `/help` | List the session commands | Yes |
| `/models` | Pick the model of the session | Yes |
| `/thinking` | Pick the reasoning effort of the session | Yes |
| `/helper-model` | Pick the model of the helper subagent | No  |
| `/helper-thinking` | Pick the reasoning effort of the helper | No  |
| `/cd` | Change the working directory | Yes |
| `/new` | Start a fresh conversation | Yes |
| `/compaction` | Shrink the conversation: drop tool results, tool calls, reasoning | Yes |
| `/image` | Attach an image to the next message | Yes |
| `/skills` | List the installed skills and load one into the conversation | No |

All commands are shared with `repl`; the `/helper-*` ones and `/skills` need agent mode (a helper subagent attached, skill loading enabled - the agent default). `/skills` shows the skills the bundled `skills_search`/`skills_read` tools discover (`.agents/skills` from the working directory up to the repository root, then `~/.agents/skills`), marks the ones already loaded, and takes a number or an id (tab completion on a tty). The picked skill lands in the system prompt as one `<skill name="...">` block - the same effect as the model calling `skills_read` - without spending a model turn on it.

## MCP-REPL (`mcp-repl`)

A diagnostic tool to interact directly with any MCP server:

- Test tool definitions and responses without invoking an LLM.
- Supports multiple transports: `--stdio <command>`, `--http <url>`, and `--sse <url>`.
- Useful for verifying new MCP servers or debugging tool-call logic.

### MCP-REPL Example Session
```sh
$ llmkit mcp-repl --stdio "npx -y @modelcontextprotocol/server-weather"
Tools available:
get_forecast(string location): Get weather forecast for a location
- string location: The city or region to check

> get_forecast("Tokyo")
Current weather in Tokyo: Sunny, 22 degrees Celsius.
[14:20:05]0.456s

> quit
```

## Interactive Chat (`repl`)

A live chat interface for LLM interaction:

- **Thinking**: See reasoning steps and tool calls as they happen in real-time.
- **Navigation**: Use slash commands for session control, see [Agent Slash Commands](#agent-slash-commands).
- **Files and Images**: Start words with `@` to autocomplete paths. Use `/image <path>` to attach pictures, or start with `--vision` to allow the model to load images itself via tools.
- **Extensibility**: Attach user-defined tools by specifying an MCP proxy configuration via `--mcp-proxy <config.jsonl>`.

### REPL Example Session

```sh
$ llmkit repl --openai http://localhost:9931/v1 --mcp-proxy calc.jsonl

> how much is 2+2?

Compute it with the calculator.

[00:00:00] [1290 tk] tool call request calc.calculator {"expression":"2+2"}

4

[00:00:00] [1290 tk]

2 + 2 = 4.
[00:00:00] [1290 tk] response provided in 0m00s
```

Same display rules as the [agent](#ai-agent-agent): status lines open with the session's elapsed clock `[HH:MM:SS]`, the `[N tk]` bracket carries the last round's token reading when the endpoint reported usage, and every turn closes with a `response provided in XmYYs` line. Unlike the agent, the repl renders reasoning and tool replies whole by default.

## One-off Calls (`call`)

Designed for automation and simple queries:

- Takes a single prompt and returns a single answer.
- Supports piping: use `--prompt -` to read input from stdin:
  `ANSWER=$(llmkit call --openai "$API_BASE" --prompt - < input.txt)`

## Runner (`runner`)

Used for integration with external applications:

- Reads JSONL conversation records from stdin and writes them to stdout.
- Supports `--vision` to enable image loading in automated streams.

## Other Features

- **Conversation Processing**: Use `prettyprint` for human-reading and `compaction` to strip technical details from logs.
- **LLM Proxying**: The `proxy` command lets you forward traffic to an LLM while monitoring the stream in your terminal.
- **MCP Infrastructure**: `mcp-proxy` allows curating and re-describing multiple upstream MCP servers into a single interface. The `agent-as-tool` command allows exposing a recorded conversation as an MCP tool for other servers.

## Command Line Flags

### Connection and Model Configuration
Requires one protocol flag (`--anthropic`, `--openai`, `--openai-responses`) and the API base URL, in that order: `<command> (--anthropic|--openai|--openai-responses) <api_base> [flags]`.

- `<api_base>`: The endpoint base URL (e.g., `http://localhost:9931/v1`).
- `--key <token>`: API key.
- `--model <name>`: Model name.
- `--max-tokens <n>`: Limit output tokens.
- `--reasoning-effort <value>`: Control reasoning depth (`high`, `medium`, `low`).
- `--system-prompt <text>`: Set the system instructions.
- `--header <name>=<value>`: Custom HTTP header.
- `--mcp-proxy <config>`: Attach a user-defined MCP server via proxy config (repeatable). See [docs/mcp-proxy-config.md](docs/mcp-proxy-config.md).
- `--terminal-tool <server.tool>`: (Call, repl, agent) Mark a tool of an attached MCP server as terminal: its response ends the conversation and is printed raw.

### Session and Agent Options
- `--prompt <text|->`: (Call only) The prompt to send.
- `--conversation-store <file>`: Save/resume conversation history.
- `--instructions '<text>'`: Append instructions to the agent's system prompt.
- `--read-only`: (Agent only) Hide file-writing built-in tools.
- `--no-helper`: Disable the helper subagent.
- `--helper-model <name>`: Set model for the helper subagent.
- `--helper-openai`, `--helper-openai-responses`, `--helper-anthropic`: Set protocol for the helper subagent.
- `--helper-api-base <url>`: Set base URL for the helper subagent.
- `--helper-key <token>`: Set API key for the helper subagent.
- `--helper-reasoning-effort <value>`: Control reasoning depth for the helper subagent.
- `--vision`: Enable the `load_image(path)` tool.
- `--max-tool-rounds <n>`: (Repl, agent) Cap the number of tool-call rounds per turn.
- `--compaction-tokens <n>`: (Agent only) Automatic compaction: when a model round's input tokens reach `n`, the agent stops, tells the user its todo list state and the resources needed to finish the current item, the conversation is compacted, then the work restarts from there. The helper subagent gets the same limit.
- `--compaction-level <1-3>`: (Agent only) Compaction depth of the automatic compaction (same levels as `/compaction`). Default `3`.
- `--image <path>` / `--image-url <url>`: Attach images to the next prompt.
- `--bell`: Ring terminal bell at turn end.
- `--end-turn-command '<cmd>'`: Run shell command at turn end.
- `--no-deepwiki`: Disable bundled DeepWiki MCP server.
- `--brave-key <token>`: Use Brave Search instead of DuckDuckGo for web search.
- `--plugin '<command>'`: Attach a stdio json-rpc conversation plugin. See [docs/plugins.md](docs/plugins.md).
- `--plugin-timeout <sec>` / `--plugin-timeout-default allow|deny`: Tune plugin failure handling.

### Transport and System Options
- `--stdio <command>`: Run command as MCP server.
- `--http <url>` / `--sse <url>`: Use HTTP/SSE transport.
- `--protocol <revision>`: MCP version to use.
- `--listen <host:port>`: (Proxy only) Local endpoint. Default `127.0.0.1:8080`.
- `--json`: (Models only) Output model list as JSON.
- `--verbose`: (Agent only) Print helper subagent activity.
- `--level <1|2|3>`: (Compaction only) Compaction depth: 1 replace tool responses, 2 drop tool records, 3 drop reasoning too.
- `--compaction-tokens <n>` / `--compaction-level <1-3>`: (Agent only) Automatic compaction at a token budget, see Session and Agent Options.

### Command-Specific Flags
- `agent-as-tool`: `[--vision] [--skill-inject] [--plugin <command>]... <seed.jsonl>` `--skill-inject` lets the wrapped agent load skills as `<skill name="...">` blocks in its system prompt.
- `builtin-mcp`: `[--read-only] [--cwd <path>] [--brave-key <token>]`.
- `mcp-repl`: `(--stdio <command> | --http <url> | --sse <url>) [--protocol <revision>] [--header <name=value>]...`.
- `proxy`: `[--key <token>] [--listen <host:port>]` after the protocol/base pair.
- `models`: `[--openai|--openai-responses|--anthropic] [--key <key>] [--header <name=value>]... [--json] <api_base>`.
- `acp`: `(--anthropic|--openai|--openai-responses) <api_base> [connection flags] [--bundle full|read-only] [--brave-key <token>]` serves the Agent Client Protocol on stdio (ndjson json-rpc) for editors like Zed; `--bundle` attaches the agent toolset (built-in MCP + DeepWiki) per session, read-only without the file-writing tools.
- `update`: `[--yes]` skip the confirmation prompt.

## Building

Build from source using GNU Make:

```sh
make          # Build binary
make check    # Run self-check tests
make check-vg # Run self-check tests and valgrind for mem leaks
make fuzz     # fuzzer to spot bugs and crashes
```

Dependencies: C11 compiler, `libcjson`, `libcurl`, `pthreads`. Windows builds use msys2, macOS builds use osxcross. See `tools/package.sh` for packaging details.

## License
Copyright (c) 2026 Daniele Guttuso.  
Distributed under the European Union Public Licence v1.2 (EUPL-1.2), `SPDX-License-Identifier: EUPL-1.2`.  
The full license text is available at <https://joinup.ec.europa.eu/collection/eupl/eupl-text-eupl-12> and in the official translations published there.  
By EUPL sec.13, the work is also additionally distributable under later EUPL versions.  
Where the license so provides, it is also distributurable under the GPL-2.0 / GPL-3.0 / LGPL / AGP / MPL / CeCILL compatible-list licenses.

# llmkit

`llmkit` is a single tool for interacting with Large Language Models (LLMs) and Model Context Protocol (MCP) servers directly from your shell.

## Getting Started

### Interactive Chat (REPL)
The `repl` command is the way to use `llmkit`: a live chat interface where you can see thinking and tool calls as they happen.

```sh
$ llmkit repl --openai http://localhost:9931/v1
```

- Navigation: Use `/help` for commands, `/models` to change the model, `/thinking` to pick the reasoning effort, `/helper-model` and `/helper-thinking` to give the helper subagent its own setup, and `/new` to start a fresh conversation.
- Images: `/image <path>` attaches a picture to the next message. `llmkit call --image <path>` / `--image-url <url>` do the same on one-off calls. Start the repl/agent/call with `--vision` and the model gets a `load_image(path)` tool to pull in images itself.
- Files: Start a word with `@` and press Tab to autocomplete file or directory paths.
- Controls: Ctrl-C stops the current turn. Ctrl-D exits.

### AI Agent with Tools
The `agent` command is a version of the chat that includes built-in MCP tools (web search, file management, process execution, and skills). It also reads instructions from an `AGENTS.md` file in your current directory, plus optional user info from `.agents/USER.md` (current dir first, then the home dir, first found wins).

```sh
$ llmkit agent --openai http://localhost:9931/v1 --conversation-store ~/chats/project.jsonl
```

- Persistence: Use `--conversation-store <file>` to save your chat history and resume it later.
- Custom instructions: `--instructions '<text>'` appends your own instructions to the agent's system prompt as one extra block, after the built-in prompt, `AGENTS.md` and `USER.md`. Unlike `--system-prompt`, the bundled agent prompt stays. The block survives `/new`. Example: `--instructions 'Answer in Italian, be terse.'`
- Safety: Use `--read-only` to hide the file-writing built-in tools (`file_create`, `file_edit`, `file_delete`, `file_copy`, `file_move`, `download`). Search and read tools stay. The helper subagent inherits the restriction.
- Notifications: `--bell` rings the terminal bell when the llm ends a turn (both `repl` and `agent`). `--end-turn-command '<command>'` runs a shell command instead, for example `--end-turn-command 'notify-send llmkit done'`. They fire on every turn end: success, interruption, or failure.
- Helper setup: `--helper-model <name>` and `--helper-reasoning-effort <value>` give the `helper` subagent its own model and reasoning effort from boot. Without them the helper inherits the session's. The `/helper-model` and `/helper-thinking` commands change them mid-session (`inherit` follows the session again).
- Helper endpoint: `--helper-openai`, `--helper-openai-responses` or `--helper-anthropic` (one at most) switch the `helper` subagent to another protocol; `--helper-api-base <url>` gives it its own base URL; `--helper-key <token>` its own api key. Each unset flag inherits the session's setting. Example: a cheap local model on the same gateway as the main one - `--helper-openai --helper-api-base http://localhost:8080/v1`.
- Safeguards: `--plugin '<command>'` (repeatable) attaches a stdio json-rpc plugin that watches the conversation and can block tool calls, tool results and prompts - see [docs/plugins.md](docs/plugins.md) and [examples/plugin-audit](examples/plugin-audit). `--plugin-timeout <sec>` (default 10, `0` = forever) bounds each plugin round trip; `--plugin-timeout-default allow|deny` (default `deny`) picks the verdict when a plugin times out, dies or answers garbage. The `helper` subagent inherits the session's plugins.

### One-off Calls
For scripts or simple questions, use the `call` command. It takes one prompt and returns one answer.

```sh
$ llmkit call --openai http://localhost:9931/v1 \
      --system-prompt "You are a helpful assistant" \
      --prompt "hello, how are you?"
```

- Piping: Use `--prompt -` to read from stdin:
  `ANSWER=$(llmkit call --openai "$API_BASE" --prompt - < input.txt)`

## Advanced Tools

### Integration and Automation
- `runner`: For external applications. It reads JSONL records from stdin and writes JSONL records to stdout.
- `agent-as-tool`: Exposes an agent conversation as a single tool for other MCP servers.
- `mcp-proxy`: Curates and re-describes upstream MCP servers.

### MCP Server Management
- `builtin-mcp`: A built-in server providing tools for web search, file operations, process control, and skills.
- `mcp-repl`: A debugging console to test tools from a specific MCP server.

```sh
$ llmkit mcp-repl --stdio 'llmkit builtin-mcp'
Tools available:
web_search(string keywords): Search on the internet
- string keywords: Space-separated search keywords
web_fetch(string url): Fetch a web page
[...]
> web_search("a test search")
URL: https://www.geeksforgeeks.org/machine-learning/generate-and-test-search/
Description: Introduction: Generate and Test Search is a heuristic search technique based on Depth First Search with Backtracking which guarantees to find a solution if done systematically and there exists a solution. In this technique, all the solutions are generated and tested for the best solution.

[...]
> 
```

### Monitoring and Debugging
- `prettyprint`: Renders a recorded JSONL conversation file into a human-readable format.
- `compaction`: Compacts a recorded JSONL conversation: replaces tool response content, drops tool and thinking records at higher levels.
- `proxy`: A local HTTP server that forwards traffic to an LLM and prints the conversation to your terminal in real-time.
- `models`: Lists available models from an endpoint.

## Command Line Reference

### General Commands
| Command | Description |
|---|---|
| `runner` | Process JSONL conversation streams |
| `agent-as-tool <seed.jsonl>` | Wrap a conversation as an MCP tool |
| `mcp-proxy <config.jsonl>` | Proxy and filter MCP servers |
| `builtin-mcp` | Start built-in MCP tools server |
| `call <flags>` | One-shot prompt/response |
| `repl <flags>` | Interactive chat |
| `mcp-repl <flags>` | Interactive MCP tool console |
| `prettyprint [file.jsonl]` | Human-readable conversation viewer |
| `compaction [--level N] [file.jsonl]` | Compact a conversation: 1 replace tool responses, 2 drop tool records, 3 drop reasoning |
| `proxy <flags>` | HTTP LLM proxy with live terminal output |
| `models <flags>` | List models of an endpoint |
| `help` | Show usage |
| `version` | Show version |
| `update` | Check and apply updates |

### Call and REPL Flags
Requires one protocol flag (`--anthropic`, `--openai`, `--openai-responses`) and the API base URL.

- `<api_base>`: The endpoint base URL (for example, `http://localhost:9931/v1`).
- `--key <token>`: API key.
- `--model <name>`: Model name.
- `--max-tokens <n>`: Limit output tokens.
- `--reasoning-effort <value>`: Control reasoning depth (for example, `high`, `medium`, `low`).
- `--system-prompt <text>`: Set the system instructions.
- `--prompt <text|->`: (Call only) The prompt to send.
- `--header <name>=<value>`: Custom HTTP header.
- `--mcp-proxy <config.jsonl>`: Attach an MCP proxy configuration.
- `--terminal-tool <server.tool>`: Mark a tool as the final output.
- `--image <path>`: Attach an image file (png, jpeg, gif, webp, max 5 MiB) to the prompt. Repeatable.
- `--image-url <url>`: Attach an image by http(s) url. Repeatable.
- `--vision`: Offer the model a `load_image(path)` tool that attaches an image to the conversation (repl, agent, call, runner: `llmkit runner --vision`, agent-as-tool).
- `--verbose`, `--conversation-store <file>`, `--no-helper`: Agent-specific options for logging, persistence, and subagent control.
- `--no-deepwiki`: Disable the bundled DeepWiki MCP server.
- `--read-only`: (Agent only) Hide the file-writing built-in tools.
- `--brave-key <token>`: (Agent only) Search through the Brave Search API instead of duckduckgo (the built-in `web_search` tool; also a `llmkit builtin-mcp` flag).
- `--plugin '<command>'`: (repl, agent) Attach a stdio json-rpc conversation plugin - repeatable, evaluation in flag order. `--plugin-timeout <sec>` and `--plugin-timeout-default allow|deny` tune failure handling. See [docs/plugins.md](docs/plugins.md).

### MCP-REPL Flags
Requires one transport flag.

- `--stdio <command>`: Run a command as the MCP server.
- `--http <url>`: Use HTTP transport.
- `--sse <url>`: Use SSE transport.
- `--protocol <revision>`: MCP version to use.
- `--header <name>=<value>`: Custom HTTP header.

### Proxy and Model Flags
- `--listen <host:port>`: (Proxy only) Local endpoint. Default `127.0.0.1:8080`.
- `--json`: (Models only) Output model list as JSON.

## Building

### Dependencies
- Linux environment with C11 compiler.
- cJSON (`libcjson-dev`).
- libcurl (`libcurl4-openssl-dev`).
- pthreads.

```sh
make          # Build binary
make check    # Run self-check tests
```

Windows builds are performed via msys2. Mac builds are performed via osxcross. See `tools/package.sh`.

### License
Copyright (c) 2026 Daniele Guttuso
Distributed under the European Union Public Licence v1.2 (EUPL-1.2), `SPDX-License-Identifier: EUPL-1.2`.
The full license text is available at <https://joinup.ec.europa.eu/collection/eupl/eupl-text-eupl-12> and in the official translations published there.
By EUPL sec.13, the work is also additionally distributable under later EUPL versions.
Where the license so provides, it is also distributable under the GPL-2.0 / GPL-3.0 / LGPL / AGPL / MPL / CeCILL compatible-list licenses.


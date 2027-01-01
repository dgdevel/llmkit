# llmkit acp

`llmkit acp` serves the Agent Client Protocol (ACP, version 1) on
stdio: newline-delimited JSON-RPC 2.0 in, newline-delimited JSON-RPC
2.0 out. ACP editors (Zed, JetBrains) spawn it as a child process and
drive llmkit as their coding agent. There is no `--listen`: the
protocol's consumers speak stdio only.

## Usage

```
usage: llmkit acp (--anthropic|--openai|--openai-responses) <api_base>
              [--key <token>] [--model <name>] [--max-tokens <n>]
              [--reasoning-effort <value>] [--system-prompt <text>]
              [--header <name=value>]...
              [--mcp-proxy <config>]... [--bundle full|read-only]
              [--brave-key <token>] [--session-store <dir>]
```

The flags match `llmkit call`: one protocol flag names the endpoint's
wire, `<api_base>` is the positional upstream base URL.

## Methods

| method | behavior |
|---|---|
| `initialize` | answers `protocolVersion:1`, `loadSession` (true only with `--session-store`), `sessionCapabilities:{resume,close}`, all `promptCapabilities` false, `mcpCapabilities:{http:true,sse:true}`, `authMethods:[]` |
| `session/new` | `{cwd, mcpServers[]}` -> {sessionId, modes:[]}`. One engine per session. The workspace rides the session: the built-in server child spawns with its own `--cwd` and `AGENTS.md` is read from the explicit dir, so sessions can carry different cwds in one process (Zed reuses the process across conversations). `mcpServers` (below) merge into the session's tools record next to the `--mcp-proxy` and `--bundle` servers. With `--session-store`: the session persists as `<dir>/<sessionId>.jsonl` (the conversation store, see below) |
| `session/load` | `{sessionId, cwd?, mcpServers[]?}` -> {}. Requires `--session-store`. Rebuilds the engine from `<dir>/<sessionId>.jsonl` (the client's `mcpServers` reconnect on the fresh engine), replays the whole conversation as `session/update` notifications (`user_message_chunk`, `agent_message_chunk`, `agent_thought_chunk`, `tool_call`, `tool_call_update`), answers `{}` after the last update. A session id already live in this process is replaced. The `cwd` param drives the tools only: the stored `system` record wins byte for byte (the repl's resume rule), a changed cwd never rewrites the prompt. Unknown id or a missing store file: `-32002` |
| `session/resume` | `{sessionId}` -> {}. A live session answers at once, no replay. An id this process never saw (or already closed): `-32002` |
| `session/close` | `{sessionId}` -> {}. Cancels a running turn (the `session/cancel` path), frees the engine, drops the slot. Idempotent: an unknown id answers `{}` too |
| `session/prompt` | text blocks joined with `\n` into one user record, the turn runs to completion streaming `session/update` notifications, the answer carries the mapped `stopReason` (`end_turn`, `max_tokens`, `refusal`, `cancelled`) |
| `session/cancel` | raises the engine's stop flag. The in-flight turn ends at its next boundary and its prompt answers `stopReason:"cancelled"`. With no turn running it is a no-op |

Unknown methods answer `-32601`, malformed lines `-32700`. Batches are
rejected. Notifications are never answered. Session ids are hex
(`acp_session_id`); `session/load` rejects any other shape (`-32602`),
so a client-supplied id never walks the filesystem.

Only the protocol rides stdout. Every log line goes to stderr, so
piped transcripts stay clean JSON Lines.

## --session-store <dir>

Persists each session as `<dir>/<sessionId>.jsonl` - the same
conversation store `llmkit agent --conversation-store` writes: one
line per transcript record (user, thinking, response, tool request,
tool response, error) plus the `system` record (prompt, headstart
listing, AGENTS.md, USER.md, loaded skill blocks). Records append as
the session runs (partial chunks included - `tlist_ingest` refolds
them on load). An automatic compaction rewrites the file whole, the
previous bytes move to `<id>.jsonl.pre-auto-compaction`.

`session/load` replays such a file into a fresh engine, the session
continues from there, appending to the same store. The flag turns
`loadSession` on in the `initialize` banner; without it the banner
keeps `loadSession:false` and `session/load` answers `-32002` (the
file is the only source of a stored session).

A store dir that cannot hold the file fails `session/new` (`-32603`):
the flag asked for persistence, a silent degraded mode would lose the
conversation. A write failure mid-session (disk full, removed dir)
stops the persistence for that session, logs once on stderr, the
conversation itself goes on - same rule the repl follows.

## --bundle full|read-only

The agent package attached at `session/new`:

- `full`: the bundled agent system prompt, `AGENTS.md` from the
  session cwd appended, the built-in mcp server (`llmkit builtin-mcp`)
  and the bundled deepwiki server (an `mcp-proxy` wrapper renaming its
  tools `repo_topics`/`repo_info`/`repo_ask`).
- `read-only`: the same, but the built-in server hides its
  file-writing tools (`--read-only`). Deepwiki stays, it is read-only
  by nature.
- no bundle: a plain llm conversation - no default prompt (only
  `--system-prompt`), no built-in tools, no deepwiki. `--mcp-proxy`
  configs still apply.

## --brave-key <token>

With a bundle attached, the built-in server's `web_search` goes
through the [Brave Search API](https://api-dashboard.search.brave.com/)
instead of the duckduckgo html page: the token rides the child's spawn
line (`--brave-key`, masked from `ps` once parsed). Without a bundle the
flag parses but nothing consumes it.

A `--mcp-proxy` server named `deepwiki` wins over the bundled one.

## mcpServers

`session/new` and `session/load` accept the protocol's `mcpServers` list
(the [session setup](https://agentclientprotocol.com/protocol/session-setup)
shape). Each entry becomes one server of the session's tools record
([records.md](records.md#tools)), the same record the `--mcp-proxy` and
`--bundle` servers ride, so its tools reach the model as
`<name>.<tool>`:

- stdio (no `type`, the default): `{name, command, args[], env[]}`.
  `command` and `args` are shell-quoted into the record's
  `command_line` (llmkit spawns every stdio server through `sh -c`, the
  quoting keeps a value with spaces or quotes intact); `env` becomes a
  quoted `env K=V ...` prefix on the same line (a missing `value` is an
  empty string). Windows has no `env` executable: an entry carrying
  `env` is rejected there.
- `http` / `sse`: `{type, name, url, headers[]}`. The `headers` list
  (`{name, value}` pairs) maps onto the record's `headers` object.

A server name already taken - by a `--mcp-proxy` config, the bundle
(`builtin`, `deepwiki`) or an earlier entry - is a non-fatal
`invalid_record` error: the entry is skipped, the session lives (the
owned name is never shadowed). A malformed entry (missing `name`,
stdio without `command`, http/sse without `url`, an unknown `type`, a
non-string `args` entry) answers `-32602` on `session/new`/`session/load`
with the reason on stderr: nothing was spawned and no session was
created. A server that fails to connect is the ordinary non-fatal
`connect_failed` (its tools simply never reach the model), the record's
own `required` semantics do not apply to client servers.

`env` and `headers` values are credentials: they ride the spawn line /
the http request only, never the protocol, the session store or a log
(the spawn line is visible to `ps`, like every `command_line` server -
the same trade-off `--mcp-proxy` configs make).

`session/resume` of a live session takes no servers: the servers the
session was built with keep running.

## Zed

`settings.json`:

```json
{
  "agent_servers": {
    "llmkit": {
      "command": {
        "path": "/usr/local/bin/llmkit",
        "args": ["acp", "--anthropic", "https://api.anthropic.com",
                 "--key", "sk-...", "--model", "claude-sonnet-4-5",
                 "--bundle", "full", "--session-store",
                 "~/.local/share/llmkit/acp-sessions"]
      }
    }
  }
}
```

Notes:
- the workspace is per session: Zed reuses one `llmkit acp` process
  across conversations, and concurrent conversations can carry
  different cwds (multi-root projects, explicit work dirs). Each
  session's built-in server child gets its own `--cwd`, `AGENTS.md`
  is read from the session's dir (`.agents/USER.md` likewise, home
  dir as the fallback), and the parent never chdirs - so
  mixed-cwd sessions stay isolated.
- `--session-store` gives Zed the resume path: Zed calls
  `session/load` when a thread is reopened, the agent replays the
  stored conversation. The store dir must exist and be writable by
  the agent process (no `~` expansion - give an absolute path).
- `session/prompt` accepts text blocks only (the advertised
  `promptCapabilities` are all false). Anything else answers
  `-32602`.

## Implementation

`src/acp.c`. The framing loop owns stdin/stdout. A detached reader
thread parses lines into a queue so `session/cancel` lands while a
turn runs. The engine bridge reuses the `call`/`repl` machinery
(`call_compile`, `call_build_agent_tools`, `repl_deepwiki_build`,
`inject_agents_md`). The engine's emit sink translates records into
`session/update` notifications (`acp_record_to_update`). The session
store reuses the repl's conversation store primitives (`store_keeps`,
`store_write`, `store_load_quiet`, `store_rewrite_file` in
`src/repl.c`): the sink appends every kept record, the user record
persists at prompt time (the sink never sees it), the automatic
compaction rewrites the file whole, `session/load` replays the
ingested transcript through the same record -> update translation.

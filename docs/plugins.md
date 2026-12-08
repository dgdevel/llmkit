# Conversation plugins (stdio json-rpc)

A plugin is a child process `llmkit repl` and `llmkit agent` spawn with
`--plugin '<command>'` that watches the conversation and can veto pieces
of it: prompts, tool calls, tool results. Typical uses: audit logs,
policy enforcement (block `process_exec` outside a project), secret
scanning of tool output before it reaches the model.

Plugins are mcp-shaped stdio peers: the same json-rpc framing as mcp
servers (one json message per line, utf-8, CR dropped), the same
`initialize` handshake. Framework-built mcp servers work as plugins
with zero glue - they just answer a few extra methods.

## CLI

```sh
llmkit agent --openai http://localhost:9931/v1 \
      --plugin 'node ./audit-plugin/index.js' \
      --plugin 'python3 ./policy.py' \
      --plugin-timeout 5 --plugin-timeout-default deny
```

- `--plugin '<command>'` repeatable; command line order = evaluation
  order. repl and agent only.
- `--plugin-timeout <sec>` per-event round trip per plugin. Default 10,
  `0` = wait forever. Also bounds the handshake.
- `--plugin-timeout-default allow|deny` verdict when a plugin times
  out, dies or answers garbage. Default `deny` (fail closed).
- spawn failure at boot is fatal (exit code 3, `connect_failed`): the
  user asked for the plugin explicitly.
- plugin stdout must carry json-rpc only; logs go to stderr (shown in
  the terminal, like mcp server stderr).

## Events

All methods are prefixed `llmkit/`. Request events expect a reply
bounded by `--plugin-timeout`; notification events carry no id and are
fire-and-forget. A missing handler (json-rpc error `-32601`) is an
**implicit pass** on every request event: implement only what you need.

### `llmkit/conversationResume` (request)

Fires on every user record entering the conversation: boot/resume, the
first prompt after `/new`, steering injected mid-turn.

```json
{"method":"llmkit/conversationResume","params":{
  "source": "start", "resumed": false,
  "record": {"type":"user","content":[{"type":"text","text":"..."}]}}}
```

`source`: `"start"` (fresh conversation), `"new"` (after `/new`),
`"steer"` (mid-turn steering record). `record` is the full user record,
images included.

Reply: text. Empty string = proceed. Non-empty = **stop**: the turn
never runs, a non-fatal `plugin_stop` error record carries the text to
the user, the session continues with a fresh prompt.

### `llmkit/toolCall` (request)

Fires before the tool runs.

```json
{"method":"llmkit/toolCall","params":{
  "id":"c1","name":"files_search","arguments":{"path":"src"}}}
```

`name` is the exposed name the model used (flattened for the bundled
server: `files_search`, not `builtin.files_search`).

Reply: text. Empty = authorize. Non-empty = **deny**: the tool never
runs, the model reads an error tool_response
`tool NAME denied: <text>`, the turn continues (the model may retry;
`max_tool_rounds` caps).

### `llmkit/toolCallResult` (request)

Fires after the tool ran, before the result reaches the transcript.

```json
{"method":"llmkit/toolCallResult","params":{
  "id":"c1","name":"files_search","arguments":{"path":"src"},
  "result":"...","isError":false,"truncated":false}}
```

`result` is capped at 64 KiB (`truncated: true` past the cap - the head
is sent). `isError` marks tool-reported failures.

Reply: text. Empty = pass. Non-empty = **deny**: the real result is
discarded, the model reads `tool NAME denied: <text>` instead. This is
the safeguard against malicious or secret-bearing tool output entering
the llm context.

### `llmkit/agentResponse` (notification)

```json
{"method":"llmkit/agentResponse","params":{"text":"..."}}
```

One per completed response text block. Thinking blocks and stream
deltas are not reported.

### `llmkit/conversationStop` (notification)

```json
{"method":"llmkit/conversationStop","params":{
  "reason":"completed","exit_code":0}}
```

Fires at every `engine_run` ending, the same moments `--end-turn-command`
observes. `reason`: `completed`, `interrupted`, `max_rounds`, `terminal`,
`error`.

## Reply text shapes

A reply's `result` collapses to text when it is a bare json string, an
object with a `text` field, or an mcp content array of text blocks -
mcp frameworks can answer with their normal tool-result shape.

## Multiple plugins

- Request events: evaluation in command line order; the first
  non-empty verdict short-circuits, later plugins are not asked.
- Notifications: sent to every plugin.
- A dead plugin (crash, EOF, garbage on stdout) stays dead; its further
  events resolve through `--plugin-timeout-default`.

## Trust model

A plugin sees prompts, tool arguments and tool results - pick plugins
with the same care as mcp servers. Denial text enters the llm context:
a compromised plugin can steer the model through it. The fail-closed
default keeps a broken plugin from silently opening the gate.

## Scope

- `repl` and `agent` only.
- `acp`, `runner`, `call`: no plugin flags, no hooks.
- The helper subagent **inherits** the session's plugins: `repl`/`agent`
  forward `--plugin`, `--plugin-timeout` and `--plugin-timeout-default`
  on the helper's own command line. The helper's prompts (written by the
  parent model) pass the same `conversationResume` gate; a veto fails
  the `helper(prompt)` invoke with `plugin_stop: <reason>`, which the
  parent model reads as a failed tool result.

## Example

[examples/plugin-audit](../examples/plugin-audit) is a compact nodejs
plugin that logs every event to a file and denies tool calls matching
a configurable list.

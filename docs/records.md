# the jsonl record catalogue

One section per record type. Each section gives what the record is, its minimal form (required fields only), and its complete form (every field of the type). Each form is a single line of valid json, because jsonl is oneline by definition. A table then describes every field.

The field order in the examples follows the order the runner itself emits. Json objects are unordered. Any order parses.

Where each type is legal:

| type | runner stdin | agent seed | mcp-proxy config | runner stdout |
|---|---|---|---|---|
| `header` | first record | first record | first record | always first |
| `llm` | yes | yes (required) | no (fatal) | never |
| `tools` | yes | yes | yes (exactly one, required) | never |
| `options` | yes | yes | no (fatal) | never |
| `system`, `user` | yes | yes | no (fatal) | yes (`system` only when the engine replaces it: agent mode's skill loading) |
| `thinking`, `response`, `tool_request`, `tool_response` | yes (replay/continuation) | yes (prefix history) | no (fatal) | yes |
| `flush` | yes | no (fatal) | no (fatal) | never |
| `start`, `error` | yes (inert) | `error` yes (inert), `start` no (fatal) | no (fatal) | yes |
| `agent-as-tool` | no (fatal, unknown type) | yes (required) | no (fatal) | never |
| `expose`, `hide` | no (fatal, unknown type) | no (fatal) | yes | never |

An unknown `type`, malformed json, or missing required fields produce a fatal `invalid_record` error record. The run stops.

## header

Optional marker of the transcript format version. The runner emits it as the first record of stdout. As input, it is only meaningful and validated as the very first record of a stream. It is inert anywhere else. Continuation transcripts contain the stdout of the previous run, its `header` included. A stream without a `header` is version 1.

minimal = complete, `version` is the only field:

```
{"type":"header","version":1}
```

| field | type | required | description |
|---|---|---|---|
| `version` | number | yes | transcript format version. `1` is the only supported value. Anything else (a missing field included) is a fatal `invalid_record` |

## llm

The llm endpoint configuration. A new `llm` record replaces the previous one. The `inference_options` apply per record. An absent field means defaults. A new `llm` record resets them.

minimal (a model-less llama.cpp style endpoint):

```
{"type":"llm","endpoint_protocol":"openai","api_base":"http://localhost:9931/v1"}
```

complete (every field, anthropic flavor):

```
{"type":"llm","endpoint_protocol":"anthropic","api_base":"https://api.anthropic.com/v1","model":"claude-sonnet-4-5","api_key":"sk-ant-api03-REPLACE-ME","headers":{"anthropic-version":"2023-06-01"},"inference_options":{"temperature":0.7,"top_p":0.9,"max_tokens":4096,"stop":["\n\nHuman:"],"top_k":40,"thinking_budget":2048,"reasoning_effort":"high","presence_penalty":0.1,"frequency_penalty":0.2,"seed":42,"stream":true}}
```

| field | type | required | description |
|---|---|---|---|
| `endpoint_protocol` | string | yes | `openai` (chat completions), `openai_responses` (responses api) or `anthropic`. Any other value is a fatal `invalid_record` |
| `api_base` | string | yes | non-empty base url including the path prefix, used verbatim without normalization. A trailing slash belongs to the caller. The runner appends only the final segment: `/chat/completions`, `/responses`, `/messages` |
| `model` | string | no | model name requested from the endpoint. When absent, the field is not sent at all. Llama.cpp style endpoints work without it. Endpoints that require it answer `api_error` |
| `api_key` | string | no | token sent as `Authorization: Bearer ...` on all protocols. It must not contain CR or LF (fatal `invalid_record`). The real anthropic api wants `x-api-key` instead. Target it through `headers`, as in the example above |
| `headers` | object | no | header name to string value, sent verbatim with every request. CR or LF in a name or value is a fatal `invalid_record`. An `Authorization` entry (matched case-insensitively) overrides `api_key` |
| `inference_options` | object | no | the normalized option set below. An absent field means defaults |

`inference_options` uses the same names for every protocol, mapped per `endpoint_protocol`. Options the current protocol does not have are silently not sent (`-` below). Unknown names are fatal `invalid_record`. Value ranges are not clamped. Violations surface as `api_error` from the endpoint.

| option | type | openai | openai_responses | anthropic |
|---|---|---|---|---|
| `temperature` | number | `temperature` | `temperature` | `temperature` |
| `top_p` | number | `top_p` | `top_p` | `top_p` |
| `max_tokens` | number | `max_tokens` | `max_output_tokens` | `max_tokens`, required: absent under anthropic is a fatal `invalid_record` |
| `stop` | string or array of strings | `stop` | - | `stop_sequences` |
| `top_k` | number | - | - | `top_k` |
| `thinking_budget` | number | - | - | `thinking: {type:"enabled", budget_tokens}`. Its presence enables thinking. It must be lower than `max_tokens` (else fatal `invalid_record`) |
| `reasoning_effort` | string | `reasoning_effort` | `reasoning: {effort}` | - |
| `presence_penalty` | number | `presence_penalty` | - | - |
| `frequency_penalty` | number | `frequency_penalty` | - | - |
| `seed` | number | `seed` | - | - |
| `stream` | boolean | `stream` | `stream` | `stream`. Default true. False calls the endpoint without streaming. The turn then emits final records only, the same final records a streamed turn emits |

`stop` entries must be strings. The array form is sent verbatim under both protocols that have the option. The openai api itself caps it at 4 strings. The runner does not.

## tools

The mcp servers whose tools are offered to the model. A new `tools` record replaces the entire list. Servers no longer listed are disconnected. Tool names exposed to the model carry the prefix `server.tool`, except on servers named `builtin` or `helper` (the agent's bundled servers, see below), whose tools list under their own bare names.

minimal (one stdio server):

```
{"type":"tools","tools":[{"type":"stdio","name":"fs","command_line":"npx -y @modelcontextprotocol/server-filesystem /tmp"}]}
```

complete (one server per transport, every field):

```
{"type":"tools","tools":[{"type":"stdio","name":"fs","command_line":"npx -y @modelcontextprotocol/server-filesystem /tmp","protocol":"2025-11-25","required":true,"terminal_tools":["read_text_file"]},{"type":"http","name":"context7","url":"https://mcp.context7.com/mcp","protocol":"2025-11-25","required":false,"headers":{"Authorization":"Bearer demo-token"}},{"type":"sse","name":"legacy","url":"https://example.invalid/mcp/sse","protocol":"2024-11-05"}]}
```

| field | type | required | description |
|---|---|---|---|
| `tools` | array | yes | the server list. Entries are objects with the fields below |

Server entry fields:

| field | type | required | description |
|---|---|---|---|
| `type` | string | yes | `stdio`, `http` (streamable http) or `sse` (legacy) |
| `name` | string | yes | server name, unique within the record (a duplicate is a fatal `invalid_record`). It is the prefix of the tool names the model sees (`name.tool_name`), except for the flattened names below |
| `command_line` | string | stdio only | full shell command including arguments. The caller owns quoting |
| `url` | string | http/sse only | server url, used verbatim |
| `headers` | object | no | header name to string value, sent with every request to this server (http/sse). CR or LF in a name or value is a fatal `invalid_record` |
| `protocol` | string | no | mcp revision, default `2025-11-25`. Accepted: the v1 revisions `2024-11-05`, `2025-03-26`, `2025-06-18`, `2025-11-25` and the stateless v2 `2026-07-28` (no `initialize` handshake). Anything else is a fatal `invalid_record` |
| `required` | boolean | no | default false. True: a connect failure stops the conversation (fatal `connect_failed`). False: the failure is a non-fatal error record and the run continues without that server's tools |
| `terminal_tools` | array of strings | no | tool names, as the server lists them (the part after the server prefix), whose selection and use ends the conversation. See below |

`terminal_tools` rules:

- The ending triggers on execution. The call runs and is answered like any other. Then the runner terminates. It is a requested ending, not an error: no `error` record, a dedicated exit code (9). Every not yet started `tool_request` of the same turn is suspended and answered with `is_error` true. This keeps transcripts replayable.
- Order is irrelevant and a repeated name is not an error. A non-string entry, or a name a connected server does not list, is a fatal `invalid_record`. This catches typos. A server that failed to connect is not validated. Its tools are not offered anyway.
- `llmkit mcp-proxy` accepts and ignores the attribute: the proxy has no conversation to end. `llmkit call --terminal-tool` and `llmkit agent-as-tool` seeds honor it.

Flattened servers: a server named `builtin` or `helper` lists its tools under their own bare names, no server prefix - the model calls `files_search` or `helper`, not `builtin.files_search`. These are the names `llmkit agent` owns: its bundled tools server and its helper subagent, one of each per conversation, so the prefix adds no signal. A `tools/call` with the old dotted form of a flattened tool still dispatches (stored transcripts replay); a bare tool name that no flattened server lists is the `no server prefix` error, like any other unprefixed name. Any other server name keeps the `name.tool` form.

## options

Execution parameters of the runner itself. Every field is optional. An absent field keeps the previous value. A new `options` record merges, it does not replace. Unknown names are fatal `invalid_record`.

minimal:

```
{"type":"options","max_tool_rounds":8}
```

complete (every field, with its default spelled out):

```
{"type":"options","max_tool_rounds":8,"tool_call_timeout":30,"stream_interval":1,"llm_connect_timeout":5,"llm_read_timeout":1200,"retain_context":false,"verbose":false,"compaction_tokens":120000,"compaction_level":3}
```

| field | type | default | description |
|---|---|---|---|
| `max_tool_rounds` | number | no limit | llm round trips before a fatal `max_tool_rounds_exceeded`. A turn counts as one round trip however many `tool_request` records it carries. The runner does not start the turn that exceeds the limit |
| `tool_call_timeout` | number (seconds) | no timeout | budget for one tool call. An expired call is answered with an `is_error` `tool_response` plus a non-fatal `tool_timeout` error, and the loop continues |
| `stream_interval` | number (seconds) | `1` | time between streamed partial records. Chunks received within the interval are merged into one record. Fractional values are allowed. `0` emits one partial record per chunk. Partials exist only while `stream` is true |
| `llm_connect_timeout` | number (seconds) | `5` | budget to establish the connection to the llm endpoint. Expiry surfaces as a fatal `connect_failed` |
| `llm_read_timeout` | number (seconds) | `1200` | budget for response data from the endpoint, first byte and between chunks alike. Expiry surfaces as a fatal `http_error` |
| `retain_context` | boolean | `false` | only meaningful in an `agent-as-tool` seed (whether `invoke` keeps one growing conversation). The runner accepts and ignores it |
| `verbose` | boolean | `false` | only meaningful in an `agent-as-tool` seed (the helper's stderr mirror renders the whole thinking and tool traffic: full arguments, whole replies). The runner accepts and ignores it. `llmkit agent --verbose` writes it into its helper's seed |
| `compaction_tokens` | number | off | automatic compaction budget. After each model round whose reported `input_tokens` reach the value (and tool traffic exists to shrink), the engine appends a user record asking the model to stop and summarize its todo list state and the resources needed; the next cleanly completed turn is the handoff, the transcript compacts (`compaction_level`), a resume user record restarts the work. A non-fatal `compaction` error record reports each run |
| `compaction_level` | number | `3` | the level of the automatic compaction, same scale as `llmkit compaction` (1 rewrite tool responses, 2 drop tool records, 3 drop reasoning too). Outside 1-3 falls back to 3 |

## system

The system prompt. The last `system` record wins. A new one replaces the previous instructions.

In `llmkit agent` the engine emits a new `system` record every time a skill loads - through the model's `skills_read` or the user's `/skills` command: the record is the previous content plus one `<skill name="NAME">...</skill>` text block, so a consumer that replays the stream sees the full current prompt at every point. The conversation store (`--store`) persists these records; a resumed session rebuilds its loaded-skill set from them.

minimal:

```
{"type":"system","content":[{"type":"text","text":"Answer in rhymes."}]}
```

complete (multiple blocks; anthropic sends them as N native blocks, openai protocols join them with `\n`):

```
{"type":"system","content":[{"type":"text","text":"You are a concise unix expert."},{"type":"text","text":"Never suggest rm -rf."}]}
```

| field | type | required | description |
|---|---|---|---|
| `content` | array | yes | list of content blocks, at least one. Only `text` blocks exist in this version |

Content block fields (`user` uses the same shape):

| field | type | required | description |
|---|---|---|---|
| `type` | string | yes | `text`, the only block type |
| `text` | string | yes | the block's text |

Block boundaries do not round-trip on the openai protocols. They are joined with `\n` into one string content there.

## user

One user turn. Each `user` record after a `response` is the next user reply. Several in a row are consecutive user messages.

minimal:

```
{"type":"user","content":[{"type":"text","text":"hello"}]}
```

complete:

```
{"type":"user","content":[{"type":"text","text":"Two facts, two blocks:"},{"type":"text","text":"the sky is blue; snow is cold."}]}
```

| field | type | required | description |
|---|---|---|---|
| `content` | array | yes | list of `text` and `image` content blocks, at least one. `text` has the same shape and rules as the `system` record's, see above |

### image blocks

`user` records can carry images next to (or instead of) text. The block
shape is anthropic-native. The openai wires translate it (see below).
`system` records stay text-only.

base64 source (the decoded image is at most 5 MiB, the per-image limit
of the anthropic api):

```
{"type":"image","source":{"type":"base64","media_type":"image/png","data":"<base64>"}}
```

url source (http/https only):

```
{"type":"image","source":{"type":"url","url":"https://example.com/x.png"}}
```

| field | type | required | description |
|---|---|---|---|
| `type` | string | yes | `image` |
| `source.type` | string | yes | `base64` or `url` |
| `source.media_type` | string | base64 only | one of `image/png`, `image/jpeg`, `image/gif`, `image/webp` |
| `source.data` | string | base64 only | standard base64 with padding, length a multiple of 4, decoding to at most 5 MiB |
| `source.url` | string | url only | an http(s) url with a non-empty host |

Block order is preserved on every wire. On the openai protocols an
image-bearing user message becomes an array of parts (`text` /
`image_url` on chat completions, `input_text` / `input_image` on
responses) instead of the joined string content; text-only messages
keep the joined string shape. The anthropic wire passes blocks verbatim.

`llmkit call --image <path>` and `--image-url <url>` build these blocks
from the command line; the repl's `/image <path>` attaches them to the
next submitted line.

With `--vision` (repl, agent, call, runner, agent-as-tool) the engine
offers the model a `load_image(path)` tool. A call loads the file and
appends the image as its own `user` record right after the tool's
response, so the model sees it on the next round; the tool's own text
answer is `image attached: <media_type, size>`. Load failures (missing
file, unknown type, over 5 MiB) answer with an error tool response
instead - no user record is added.

## thinking

A reasoning-trace block, emitted while the model thinks. On stdout it arrives as `partial` records, then one final record closing the block. On input (replay) partials concatenate before the final one.

minimal:

```
{"type":"thinking","text":"The user wants a directory listing."}
```

complete (a final, signed record as a transcript stores it):

```
{"type":"thinking","text":"The user wants a directory listing; I should call the fs tool.","partial":false,"signature":"EqoBCkgIBxgCKkVA7VA7"}
```

| field | type | required | description |
|---|---|---|---|
| `text` | string | yes | the reasoning trace. Each streamed record carries only the text received since the previous `thinking` record of the same block |
| `partial` | boolean | no | true on every streamed record except the last one of its block. It stays true on the last emitted record when the turn is stopped externally. Trailing partials are how a transcript denotes that. On input an absent field counts as true |
| `signature` | string | no | opaque token the endpoint returns when it signs thinking blocks (the anthropic `signature`, under openai_responses the complete serialized `{type:"reasoning"}` item). It sits on the final record of its block only, always present there (an empty string when the endpoint does not use one), and is replayed verbatim |

## response

Assistant text. It is the final record of a turn without tool calls. It is final for the conversation when no steering is pending. Text before tool calls in the same turn also arrives as `response` records (no `usage`, no `finish_reason` there).

minimal:

```
{"type":"response","text":"Hello! How can I help?"}
```

complete (a streamed final pair as a transcript stores it, the second record carries the turn totals):

```
{"type":"response","text":"The directory holds ","partial":true}
{"type":"response","text":"two files: notes.txt and report.md.","partial":false,"usage":{"input_tokens":501,"output_tokens":22},"finish_reason":"stop"}
```

| field | type | required | description |
|---|---|---|---|
| `text` | string | yes | the response text. Each streamed record carries only the text received since the previous `response` record of the same block |
| `partial` | boolean | no | same rule as `thinking`: true on every streamed record except the last one of its block, and on the last emitted record of an externally stopped turn. An absent field counts as true on input |
| `usage` | object | no | token counts, on the final record of the turn only. Fields below |
| `finish_reason` | string | no | why the turn ended, on the final record of the turn only. Normalized across protocols: `stop`, `length`, `content_filter`, `tool_use` (other endpoint values pass through verbatim) |

`usage` fields:

| field | type | description |
|---|---|---|
| `input_tokens` | number | tokens of the turn's request, as the endpoint reports them |
| `output_tokens` | number | tokens of the turn's generated output |

## tool_request

A tool call emitted by the model at the end of a turn, the alternative ending to a final `response`. Emitted complete, never streamed.

minimal:

```
{"type":"tool_request","tool":"fs.list_directory","arguments":{"path":"/tmp"},"id":"call_01"}
```

complete (the last request of its turn also carries the turn totals; `arguments` is optional, an omitted object means no arguments):

```
{"type":"tool_request","tool":"fs.read_text_file","arguments":{"path":"/tmp/notes.txt"},"id":"call_02","usage":{"input_tokens":412,"output_tokens":36},"finish_reason":"tool_use"}
```

| field | type | required | description |
|---|---|---|---|
| `tool` | string | yes | tool name as exposed to the model, prefixed with the mcp server name (`server.tool_name`) |
| `arguments` | object | no | the tool arguments. The runner always emits an `arguments` object (`{}` for no arguments). On input an omitted field means none. A non-object value is a fatal `invalid_record` |
| `id` | string | yes | unique identifier within the conversation. It pairs the answering `tool_response` to this request |
| `usage` | object | no | turn totals, on the final `tool_request` of the turn only. Same fields as the `response` record's |
| `finish_reason` | string | no | normalized end-of-turn reason, on the final `tool_request` of the turn only. `tool_use` in practice |

## tool_response

The runner's answer to a `tool_request`, paired by `id`. It is synthesized with `is_error` true for failed, timed out, or suspended calls. A request is never left unanswered. This is what keeps transcripts replayable.

minimal:

```
{"type":"tool_response","id":"call_01","text":"notes.txt\nreport.md"}
```

complete:

```
{"type":"tool_response","id":"call_02","text":"tool not found: fs.missing_tool","is_error":true}
```

| field | type | required | description |
|---|---|---|---|
| `id` | string | yes | the `id` of the `tool_request` this record answers |
| `text` | string | yes | the payload as text. Multiple text content blocks of one mcp result are joined with `\n`. A result with non-text (or no) content is a failed call: `is_error` true plus a non-fatal `tool_failed` |
| `is_error` | boolean | no | default false. The runner emits the field only when true |
| `usage` | object | no | subagent-reported token counts (same fields as the response record's) - stamped when the answering tool server reports its own model usage (the helper subagent); not the model's turn usage |

## error

In-channel error report. On input it is inert, so transcripts containing errors stay replayable.

minimal (fatal defaults to true):

```
{"type":"error","code":"api_error","message":"401 unauthorized"}
```

complete:

```
{"type":"error","code":"connect_failed","message":"mcp server 'fs' failed to connect","fatal":false}
```

| field | type | required | description |
|---|---|---|---|
| `code` | string | yes | machine readable code, from the catalog below |
| `message` | string | yes | human readable description |
| `fatal` | boolean | no | default true. The runner always emits the field explicitly. True stops the conversation loop and exits nonzero |

Codes (`fatal` follows the default except where noted):

| code | fatal | description |
|---|---|---|
| `invalid_record` | per case | the jsonl protocol on stdin was violated |
| `connect_failed` | yes, except non-required mcp server | mcp server or llm endpoint connection failure |
| `http_error` | yes | transport level failure talking to the llm endpoint |
| `api_error` | yes | the llm endpoint returned an application error |
| `tool_failed` | no | tool execution failed. The call is answered `is_error` true |
| `tool_timeout` | no | `tool_call_timeout` expired. Same answer rule as `tool_failed` |
| `max_tool_rounds_exceeded` | yes | `max_tool_rounds` loop cap reached |
| `io_error` | yes, except no in the dropped-records case | stdin failure, or records that never received a `flush` and were dropped at exit |
| `interrupted` | yes | the conversation was stopped externally (SIGINT) |

## flush

Control record: start (or resume) the conversation with all records received so far. Integrators that keep stdin open for steering emit it. The runner answers each consumed `flush` with a `start` marker on stdout. It has no fields. Minimal = complete:

```
{"type":"flush"}
```

A `flush` with no new records since the previous one is a no-op answered with a non-fatal `invalid_record`.

## start

Marker the runner emits on stdout when a `flush` actually starts or resumes the conversation. In input it is inert (this is what makes transcripts replayable). It is invalid in a seed or proxy config. It has no fields. Minimal = complete:

```
{"type":"start"}
```

## agent-as-tool

Configures the `invoke` tool that `llmkit agent-as-tool` exposes on its mcp interface. It is valid only in a seed file. The runner treats it as an unknown type (fatal). Both fields are optional. A seed with `retain_context` (see the options record) also exposes a `context_reset` tool: the caller can drop the helper's accumulated memory and return it to the bare seed.

minimal:

```
{"type":"agent-as-tool"}
```

complete:

```
{"type":"agent-as-tool","tool_description":"A research tool that goes online and returns useful information","input_description":"keywords to be searched"}
```

| field | type | required | description |
|---|---|---|---|
| `tool_description` | string | no | description of the `invoke` tool offered to the model in the tool list. When absent, no description is sent |
| `input_description` | string | no | description of the `invoke` tool's single `input` argument. When absent, no description is sent |

## expose

Declares one upstream tool exposed by `llmkit mcp-proxy`, with its exposed presentation. Valid only in a proxy config.

minimal (expose under the upstream name, unchanged):

```
{"type":"expose","tool":"fs.read_text_file"}
```

complete (renamed tool and renamed, redescribed argument):

```
{"type":"expose","tool":"fs.list_directory","name":"list_dir","description":"List one directory","arguments":{"path":{"name":"folder","description":"absolute folder path to list"}}}
```

| field | type | required | description |
|---|---|---|---|
| `tool` | string | yes | upstream tool selector, `server.tool` naming a server of the config's `tools` record. A server absent from it, or a tool a connected server does not list, is a fatal startup error |
| `name` | string | no | name the proxy exposes. The default is the `tool` selector itself. Exposed names must stay unique (fatal) |
| `description` | string | no | tool description the proxy exposes. The default is the upstream description |
| `arguments` | object | no | renames and description overrides for the tool's arguments. See below |

`arguments` maps upstream argument names (top level input schema properties) to objects with both fields optional. A named argument that is not a top level property keeps its identity. Renames carry the schema's `required` list along. The resulting argument names must stay unique (fatal). Calls map the names back before forwarding.

| field | type | required | description |
|---|---|---|---|
| `name` | string | no | exposed argument name, renames the upstream property |
| `description` | string | no | exposed argument description, overrides the upstream one |

## hide

Removes one upstream tool from what `llmkit mcp-proxy` exposes. Valid only in a proxy config. Minimal = complete:

```
{"type":"hide","tool":"fs.write_file"}
```

| field | type | required | description |
|---|---|---|---|
| `tool` | string | yes | upstream tool selector, `server.tool` naming a server of the config's `tools` record. Same resolution rules as `expose` |

Mixing `expose` and `hide` in one config is fatal: expose records form a whitelist, hide records a blacklist, and no selection at all exposes everything. Each upstream tool can be named by at most one `expose`/`hide` record (fatal otherwise). Whitelist mode follows the `expose` record order. Default and blacklist mode follow the `tools` record server order, then each server's own listing order.

The conversation rules around these records (the loop, steering, replay constraints, the per-protocol wire mapping) are specified in the archived requirements document (`git show docs-archive:docs/requirements.md`). Runnable files that use every record type live in [examples/](../examples/).

# plugin-audit: a llmkit conversation plugin in nodejs

A compact, dependency-free example of `--plugin`: an audit log of every
conversation event plus a small tool-call policy. Read `index.js` top
to bottom - that is the whole plugin.

## What it does

- logs every `llmkit/*` event (prompts, tool calls, tool results,
  agent responses, turn endings) to `./audit.log`, one json line each
- denies tool calls whose name matches `LLMKIT_PLUGIN_DENY` (default
  `process_exec,file_delete`; `prefix*` wildcards work; set the
  variable empty to log only)
- denies tool results that carry an aws key or a private key block -
  the real result never reaches the model, it reads the denial instead
- denies prompts containing `[[audit-block-me]]` (a toy example of the
  conversationResume veto)

## Run it

```sh
make                       # build llmkit
cd examples/plugin-audit
npm install                # nothing to download - pins the metadata only
cd ../..

llmkit agent --openai http://localhost:9931/v1 \
      --plugin 'node examples/plugin-audit/index.js'
```

then chat; watch `./audit.log` grow in another terminal:

```sh
tail -f audit.log
```

Tuning flags on the llmkit side:

```sh
llmkit agent --openai http://localhost:9931/v1 \
      --plugin 'node examples/plugin-audit/index.js' \
      --plugin-timeout 5 --plugin-timeout-default deny
```

## Protocol cheat sheet

| event | kind | our reply |
|---|---|---|
| `llmkit/conversationResume` | request | text: empty = go, non-empty = stop turn |
| `llmkit/toolCall` | request | text: empty = authorize, non-empty = deny |
| `llmkit/toolCallResult` | request | text: empty = pass, non-empty = discard result |
| `llmkit/agentResponse` | notification | none |
| `llmkit/conversationStop` | notification | none |

Unimplemented methods answer json-rpc `-32601`, which llmkit reads as
an implicit pass - a minimal plugin is three cases: `initialize`, one
event, done.

Full protocol: [../../docs/plugins.md](../../docs/plugins.md).

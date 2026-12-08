# examples

Runnable examples for every llmkit command and every jsonl record type -
the record catalogue itself now lives in [../docs/records.md](../docs/records.md).

```
examples/
|-- runner/
|   |-- minimal.jsonl             the smallest conversation that runs
|   |-- complete.jsonl            every input record type in one file
|   `-- continuation.jsonl        a replayable transcript plus a new user turn
|-- agent-as-tool/
|   |-- minimal.jsonl             smallest valid agent seed
|   `-- complete.jsonl            agent with tools, options, system, history
|-- mcp-proxy/
|   |-- minimal.jsonl             proxy everything from one server
|   |-- expose.jsonl              whitelist mode with renames
|   `-- hide.jsonl                blacklist mode
|-- plugin-audit/                 a --plugin conversation plugin in nodejs:
|   `-- index.js                  audit log + tool-call policy (docs/plugins.md)
`-- scripts/                      bash invocations of the commands
    |-- help-version.sh           llmkit help / llmkit version
    |-- runner-minimal.sh         llmkit runner < minimal.jsonl
    |-- runner-complete.sh        llmkit runner < complete.jsonl
    |-- runner-continue.sh        input + previous output + new user record
    |-- runner-steer.sh           steering: flush while a turn is in flight
    |-- agent-as-tool.sh          raw json-rpc over the stdio mcp interface
    |-- mcp-proxy.sh              raw json-rpc over the stdio mcp interface
    |-- builtin-mcp.sh            raw json-rpc with the built-in mcp tools
    |-- call-minimal.sh           llmkit call: one prompt, plain text answer
    |-- call-prompt-stdin.sh      llmkit call with the prompt piped on stdin
    |-- call-anthropic.sh         llmkit call against the real anthropic api
    |-- call-openai-responses.sh  llmkit call on the responses api, --key auth
    |-- call-mcp-proxy.sh         llmkit call with tools from --mcp-proxy
    |-- call-terminal-tool.sh     --terminal-tool ends it, exit 9, tool text
    |-- repl-minimal.sh           llmkit repl: the interactive chat
    |-- repl-scripted.sh          a piped session, one turn per line
    |-- agent-store.sh            llmkit agent: built-in tools, AGENTS.md,
    |                             a conversation store that resumes
    |                             (add --read-only to hide file writes)
    |-- agent-dialog.sh           llmkit agent behind a dialog menu: pick
    |                             a new (timestamped) or stored conversation
    |-- mcp-repl.sh               a piped mcp-repl session over builtin-mcp
    |-- prettyprint.sh             a saved transcript rendered repl-style
    `-- proxy.sh                   llmkit proxy in front of llama.cpp, one watched request
```

## prerequisites

```sh
make    # builds ./llmkit (needs libcjson and libcurl)
```

The runner examples talk to an openai-compatible or anthropic-compatible
endpoint. The shipped files assume a local llama.cpp (`llama server -m model.gguf`);
edit the `llm` record of any example to point it
elsewhere - see [../docs/records.md](../docs/records.md) for the
field-by-field catalogue.
`examples/runner/complete.jsonl` targets the real anthropic api and contains
a placeholder `x-api-key` you must replace. The `call-*.sh` scripts assume
the same endpoints; `call-anthropic.sh` wants `ANTHROPIC_API_KEY` set and
`call-openai-responses.sh` wants `OPENAI_API_KEY` (or edit the placeholder
in place).

`mcp-proxy.sh` spawns `npx -y @modelcontextprotocol/server-filesystem /tmp`
as its upstream server, so it needs node/npx (first run downloads the
package). It never talks to an llm endpoint. `builtin-mcp.sh` drives the
built-in tool server the same raw way: no dependencies, it writes a small
`builtin-example.txt` in the working directory (and its `web_fetch` /
`web_search` tools want network access when called). `call-mcp-proxy.sh`
and `call-terminal-tool.sh` spawn the same upstream through `--mcp-proxy`
and additionally need the llm endpoint. The `repl-*.sh` scripts need the llm
endpoint; `repl-minimal.sh` wants an interactive terminal (the styled chat),
while `repl-scripted.sh` pipes its turns and shows the plain non-tty
rendering. `prettyprint.sh` needs nothing at all - it replays
`runner/continuation.jsonl` offline.

## quick start

```sh
./examples/scripts/help-version.sh
./examples/scripts/runner-minimal.sh
./examples/scripts/mcp-proxy.sh
```

Or by hand:

```sh
llmkit runner < examples/runner/minimal.jsonl
llmkit call --openai http://localhost:9931/v1 --prompt "hello"
```

Every `.jsonl` file here is one record per line: jsonl is oneline by
definition, and each line is valid, formatted json you can paste into a
`jq .` or a json pretty printer to read it expanded:

```sh
jq . examples/runner/complete.jsonl
```

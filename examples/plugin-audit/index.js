#!/usr/bin/env node
/* llmkit conversation plugin: audit log + tool-call policy.
 *
 * spawned by `llmkit repl` / `llmkit agent` through --plugin. speaks
 * ndjson json-rpc on stdio: initialize handshake, then llmkit/* events.
 * every event lands in the audit file (default ./audit.log, override
 * with LLMKIT_PLUGIN_AUDIT); tool calls whose name matches a pattern
 * in the deny list are blocked with a reason the model reads.
 *
 * deny list: comma separated in LLMKIT_PLUGIN_DENY, default
 * "process_exec,file_delete" - set it empty ("") to only log.
 *
 * reply contract (docs/plugins.md): request events answer with an mcp
 * content array; empty text = pass, non-empty = deny/stop. events we
 * do not handle answer -32601, which llmkit treats as an implicit
 * pass - so this file only implements what it cares about. */

'use strict';

const readline = require('readline');

const AUDIT = process.env.LLMKIT_PLUGIN_AUDIT || './audit.log';
const DENY = (process.env.LLMKIT_PLUGIN_DENY !== undefined)
  ? process.env.LLMKIT_PLUGIN_DENY
  : 'process_exec,file_delete';
const denyList = DENY.split(',').map(s => s.trim()).filter(Boolean);

const fs = require('fs');
const logStream = fs.createWriteStream(AUDIT, { flags: 'a' });

function audit(method, params) {
  logStream.write(JSON.stringify({
    t: new Date().toISOString(),
    method,
    params
  }) + '\n');
}

/* one json-rpc reply line on stdout (stdout is the protocol channel:
 * console.log would do too, but writeSync keeps the ordering strict) */
function reply(id, result) {
  process.stdout.write(JSON.stringify({ jsonrpc: '2.0', id, result }) + '\n');
}

function denyText(id, text) {
  reply(id, { content: [{ type: 'text', text }] });
}

/* the tool-name check: exact names, or a `prefix*` wildcard entry */
function deniedBy(name) {
  for (const pat of denyList) {
    if (pat.endsWith('*') && name.startsWith(pat.slice(0, -1))) return pat;
    if (pat === name) return pat;
  }
  return null;
}

const rl = readline.createInterface({ input: process.stdin });

rl.on('line', line => {
  line = line.trim();
  if (!line) return;
  let msg;
  try {
    msg = JSON.parse(line);
  } catch {
    return; /* not json: ignore, stdout stays clean */
  }
  const method = msg.method;
  const id = msg.id;

  if (method === 'initialize') {
    reply(id, {
      protocolVersion: msg.params && msg.params.protocolVersion,
      capabilities: {},
      serverInfo: { name: 'llmkit-plugin-audit', version: '1.0.0' }
    });
    return;
  }
  if (method === 'notifications/initialized' || method === 'ping') {
    return; /* notifications: no reply */
  }
  if (!method || !method.startsWith('llmkit/')) {
    if (id !== undefined)
      process.stdout.write(JSON.stringify({
        jsonrpc: '2.0', id,
        error: { code: -32601, message: 'method not found' }
      }) + '\n');
    return;
  }

  audit(method, msg.params || {});

  switch (method) {
    case 'llmkit/conversationResume': {
      /* policy example: refuse prompts that carry a marker phrase */
      const rec = msg.params.record;
      const text = JSON.stringify(rec || {});
      if (text.includes('[[audit-block-me]]')) {
        denyText(id, 'prompt blocked by the audit plugin');
        return;
      }
      reply(id, { content: [{ type: 'text', text: '' }] });
      return;
    }
    case 'llmkit/toolCall': {
      const name = msg.params.name || '';
      const pat = deniedBy(name);
      if (pat) {
        denyText(id, `${name} is blocked by the audit plugin (pattern ${pat})`);
        return;
      }
      reply(id, { content: [{ type: 'text', text: '' }] });
      return;
    }
    case 'llmkit/toolCallResult': {
      /* policy example: keep obvious secrets out of the model context */
      const res = String(msg.params.result || '');
      if (/AKIA[0-9A-Z]{16}|-----BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY-----/.test(res)) {
        denyText(id, 'tool result matched a secret pattern and was withheld');
        return;
      }
      reply(id, { content: [{ type: 'text', text: '' }] });
      return;
    }
    case 'llmkit/agentResponse':
    case 'llmkit/conversationStop':
      /* notifications: no id, nothing to answer - the audit line above
       * is the whole point of these two for this plugin */
      return;
    default:
      if (id !== undefined)
        process.stdout.write(JSON.stringify({
          jsonrpc: '2.0', id,
          error: { code: -32601, message: 'method not found' }
        }) + '\n');
  }
});

rl.on('close', () => {
  logStream.end(() => process.exit(0));
});

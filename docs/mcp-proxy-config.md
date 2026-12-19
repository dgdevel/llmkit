# MCP Proxy Configuration

This document describes the configuration format for the `llmkit mcp-proxy`. This command allows you to create an MCP server that acts as a gateway to multiple upstream MCP servers, providing control over which tools are exposed, how they are named, and how their arguments are mapped.

## Format

The configuration file is written in JSON Lines (`jsonl`) format, where each line contains a single JSON object.

## Configuration Records

### Header Record
An optional header record can be placed at the beginning of the file. It is used for versioning.

```json
{"type": "header", "version": 1}
```

### Tools Record
A configuration must contain exactly one `tools` record. This record defines which upstream MCP servers the proxy should connect to.

```json
{
  "type": "tools",
  "tools": [
    { "name": "weather", "command": "npx", "args": ["-y", "@modelcontextprotocol/server-weather"] },
    { "name": "filesystem", "command": "npx", "args": ["-y", "@modelcontextprotocol/server-filesystem", "/home/user"] }
  ]
}
```

### Exposure Control records
After the tools record, you can define how tools from these servers are presented to the client. There are two mutually exclusive modes: **Expose mode** (whitelist) and **Hide mode** (blacklist).

#### Expose Mode (Whitelist)
Only tools explicitly listed with an `expose` record will be visible to the client.

```json
{
  "type": "expose", 
  "tool": "weather.get_forecast", 
  "name": "weather_forecast", 
  "description": "Get weather forecast for a location"
}
```

- `tool`: The selector, formatted as `server.tool_name`.
- `name`: (Optional) The name presented to the client. Defaults to `server.tool_name`.
- `description`: (Optional) Overrides the tool's original description.
- `arguments`: (Optional) An object used to rename or describe specific arguments.

#### Hide Mode (Blacklist)
All tools from connected servers are exposed except those listed with a `hide` record.

```json
{
  "type": "hide", "tool": "filesystem.list_directory" }
```

- `tool`: The selector, formatted as `server.tool_name`.

## Argument Mapping

When using the `expose` record, you can modify the input schema of a tool by mapping its arguments. This allows you to rename arguments or provide better descriptions without modifying the upstream server.

```json
{
  "type": "expose", 
  "tool": "weather.get_forecast", 
  "arguments": { 
    "city": { "name": "location", "description": "The city to check weather for" } 
  } 
}
```

In the example above, the client will see the argument as `location`, but the proxy will map it back to `city` before calling the upstream weather server.

## Validation Rules

- The configuration file must contain exactly one `tools` record.
- A header record is allowed only at the beginning.
- You cannot mix `expose` and `hide` records in the same configuration file.
- Tool selectors must match existing tools and servers defined in the `tools` record.
- Exposed names must be unique.
- Renamed arguments must also have unique names within the tool.

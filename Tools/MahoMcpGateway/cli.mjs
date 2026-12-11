#!/usr/bin/env node
/// @file
/// @brief `maho-mcp-gateway` -- the CLI of the Maho M7 Phase 4 concurrency gateway.
///
/// Two transports, one bridge:
///   - `--http-port=<N>` serves standard MCP over Streamable HTTP (`POST /mcp`), one engine session per
///     `Mcp-Session-Id`. `0` asks the OS for a free port and the chosen one is announced on stderr as
///     `MCP_GATEWAY_READY httpPort=<P> busPort=<B>`.
///   - `--stdio` bridges one local MCP client (newline-delimited JSON-RPC 2.0) to a single engine
///     session -- the shape Claude Desktop / Cursor expect from a local server child process.
///
/// It needs a RUNNING `MahoAgentHost.exe --bus-port=<N>`; it never starts one, because the engine host
/// is the shared world that several gateways / native clients may attach to at the same time.

import { McpGateway, startHttpGateway, startStdioGateway } from './mcp_gateway.mjs';

const USAGE = `maho-mcp-gateway --bus-port=<N> [--bus-host=127.0.0.1] [--token=...]

  --bus-host=<host>   MahoAgentHost address (default 127.0.0.1)
  --bus-port=<N>      MahoAgentHost MASP/1 port (the AGENT_BUS_READY port= line). Required.
  --token=<secret>    Optional --bus-token of the host.
  --http-port=<N>     Serve Streamable HTTP MCP on this port (0 = OS-assigned). Prints MCP_GATEWAY_READY.
  --http-bind=<host>  Bind address of the HTTP listener (default 127.0.0.1).
  --stdio             Bridge one stdio MCP client instead of HTTP.
  --timeout=<ms>      Per-request deadline against the engine (default 30000; captures get 60 s).
  --help              This text.
`;

/** @brief Parses `--key=value` / `--key value` / `--flag` into a plain object. */
export function parseArgs(argv) {
  const options = {};
  for (let index = 0; index < argv.length; index += 1) {
    const token = argv[index];
    if (!token.startsWith('-')) {
      continue;
    }
    const trimmed = token.replace(/^--?/, '');
    const equals = trimmed.indexOf('=');
    if (equals >= 0) {
      options[trimmed.slice(0, equals)] = trimmed.slice(equals + 1);
      continue;
    }
    const next = argv[index + 1];
    if (next !== undefined && !next.startsWith('-')) {
      options[trimmed] = next;
      index += 1;
      continue;
    }
    options[trimmed] = true;
  }
  return options;
}

async function main() {
  const options = parseArgs(process.argv.slice(2));
  if (options.help) {
    process.stdout.write(USAGE);
    return 0;
  }
  const busPort = Number(options['bus-port'] ?? Number.NaN);
  if (!Number.isInteger(busPort) || busPort <= 0 || busPort > 65535) {
    process.stderr.write(`maho-mcp-gateway: --bus-port=<N> is required\n\n${USAGE}`);
    return 2;
  }

  const gateway = new McpGateway({
    busHost: String(options['bus-host'] ?? '127.0.0.1'),
    busPort,
    token: String(options.token ?? ''),
    requestTimeoutMs: Number(options.timeout ?? 30000),
    logger: (message) => process.stderr.write(`[gateway] ${message}\n`),
  });

  if (options.stdio) {
    process.stderr.write(`[gateway] stdio bridge -> MASP ${gateway.busHost}:${gateway.busPort}\n`);
    await startStdioGateway(gateway);
    return 0;
  }

  const httpPort = Number(options['http-port'] ?? 0);
  if (!Number.isInteger(httpPort) || httpPort < 0 || httpPort > 65535) {
    process.stderr.write('maho-mcp-gateway: --http-port=<N> must be 0..65535\n');
    return 2;
  }

  const bound = await startHttpGateway(gateway, {
    port: httpPort,
    host: String(options['http-bind'] ?? '127.0.0.1'),
  });
  // THE handshake line: a harness / an IDE launcher parses exactly this to find the port it just caused.
  process.stderr.write(`MCP_GATEWAY_READY httpPort=${bound.port} busPort=${busPort}\n`);

  const shutdown = async () => {
    try {
      await bound.close();
    } finally {
      process.exit(0);
    }
  };
  process.on('SIGINT', shutdown);
  process.on('SIGTERM', shutdown);
  return new Promise(() => {});
}

main()
  .then((code) => {
    if (typeof code === 'number') {
      process.exit(code);
    }
  })
  .catch((error) => {
    process.stderr.write(`maho-mcp-gateway: ${error?.stack ?? error}\n`);
    process.exit(1);
  });
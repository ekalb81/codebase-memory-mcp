# Share MCP across local agent sessions

For agents that support Streamable HTTP, one native listener can replace a separate stdio process per connection. The listener starts the normal per-account daemon on the first MCP initialization. The daemon still coordinates indexing jobs and watches. Index workers can appear temporarily. Existing stdio clients continue to use their own frontend processes.

## Bind each checkout once

Choose a different random bearer token for each checkout and permission level. A token always selects its configured absolute directory, including uncommitted changes in a linked Git worktree. Branch names and commit hashes play no part in this selection. Several sessions can share a token. Each receives a separate session ID and cancellation state.

Use a secret manager or generate tokens in the launching shell. This PowerShell 7 example creates new values for the current shell. Start the listener and the relevant client from environments containing the same values. Give each client only the credentials it needs.

```powershell
$env:CBM_MAIN = [Convert]::ToHexString([Security.Cryptography.RandomNumberGenerator]::GetBytes(32))
$env:CBM_SIDE = [Convert]::ToHexString([Security.Cryptography.RandomNumberGenerator]::GetBytes(32))
$env:CBM_VIEW = [Convert]::ToHexString([Security.Cryptography.RandomNumberGenerator]::GetBytes(32))
.\scripts\start-shared-mcp.ps1 -Binary .\build\c\codebase-memory-mcp.exe -Port 9750 `
    -Workspace 'CBM_MAIN=C:\src\project','CBM_SIDE=C:\src\feature' `
    -ReadOnlyWorkspace 'CBM_VIEW=C:\src\project'
```

Call the helper from a login script or a harness launch script for automatic startup. It checks the listener's executable and command line and reuses a matching instance. Use the same ordered bindings each time. It refuses a conflicting listener. It cannot detect changed secret values. Restart the listener after rotating tokens or changing the binding list. No login task is installed for you.

For a foreground server on any supported platform, set the named variables first and run the binary directly. For example, on Linux or macOS run

```sh
codebase-memory-mcp --mcp-http=9750 \
  --http-workspace="CBM_MAIN=$HOME/src/project" \
  --http-workspace="CBM_SIDE=$HOME/src/feature" \
  --http-readonly="CBM_VIEW=$HOME/src/project"
```

The first argument must be `--mcp-http=PORT`. Port zero selects an available port. The server prints its URL once it is ready. Existing workspace grants and `CBM_ALLOWED_ROOT` still apply. The listener reads secrets from the named environment variables, then removes those variables from its environment before launching the daemon. Use dedicated variable names and at least 32 random characters per token. Keep values out of version control.

## Connect agents

For Codex, put this in the trusted checkout's local `.codex/config.toml`. Set `bearer_token_env_var` to `CBM_SIDE` in the feature worktree. Omit the previous stdio entry for this server so Codex doesn't start a second copy. Keep the configuration local to the checkout.

```toml
[mcp_servers.codebase_memory]
url = "http://127.0.0.1:9750/mcp"
bearer_token_env_var = "CBM_MAIN"
```

For Claude Code or another HTTP MCP client, use the same URL and set the `Authorization` header to `Bearer <token>` through the client's secret configuration. A client using the main checkout's token will always see the main checkout, regardless of where the client was launched. HTTP clients do not reliably send a working directory.

Call `index_repository` with `{}` to build or refresh the bound checkout. For long jobs use `{"async":true}` and poll the same tool with `{"status":true}`. Read tools such as `query_graph` and `search_graph` select the index automatically. The daemon checks the stored root before serving a read, including for previously named indexes. Changes become visible after a refresh by the watcher or an explicit reindex.

Read-only tokens can inspect an existing index. Writable tokens additionally allow indexing the bound checkout. The HTTP tool list excludes global administration, deletion, and cross-project operations. Use the CLI or stdio for those. This is a local service for trusted checkouts on one user account. It is not an OS sandbox for hostile repositories or mutually untrusted users.

## Lifecycle and limits

- The listener accepts IPv4 loopback connections at `/mcp`. It rejects browser Origin headers. It uses JSON replies to POST, accepts notifications with HTTP 202, and handles DELETE to close a session. GET streams are disabled.
- Send the negotiated protocol version and the returned `Mcp-Session-Id` with the original bearer token. A missing or expired session returns HTTP 404 for a stale ID. Initialize again. Check index status before repeating a write if delivery was uncertain.
- The listener permits 64 bindings, 112 open sessions, 32 concurrent requests, and 1 MiB request bodies. The daemon accepts up to 128 connections across transports. Requests in one session run sequentially. Use separate sessions for parallel work. Overload returns HTTP 503.
- Idle sessions expire after 1,800 seconds. An active request is exempt. Set `--http-session-seconds=N` or `-SessionSeconds N` to change this. The session-managed daemon can exit after the final client disconnects. A permanent daemon stays up.
- By default the listener stays ready between sessions. For automatic listener shutdown, set `--http-idle-seconds=N` or `-IdleSeconds N` to a positive number of seconds without sessions. Run the startup helper before the next harness launch. An HTTP URL alone cannot launch a stopped process.
- Use the same build for all clients on a user account. Stop any incompatible CBM daemon before switching builds. To stop a foreground listener use Ctrl+C. To stop a hidden listener, close its clients and stop its specific listener PID. Leave other CBM processes alone.

## Verify the build

Run `make -f Makefile.cbm test-shared-http` or `python tests/shared_http.py build/c/codebase-memory-mcp.exe` on Windows. The suite uses disposable profiles and repositories and requires Git. Run it without other CBM instances from the same executable so the Windows process count is meaningful.

Set `CBM_TEST_CODEX` to the absolute path of the Codex CLI to exercise 24 real Codex threads against three temporary project configurations. The test calls tools through the local app-server protocol without submitting a model turn.

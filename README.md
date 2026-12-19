<p align="center"><img src="assets/logo.svg" alt="Dibs logo" width="160"></p>

# Dibs 🥤

A lightweight C++ [MCP](https://modelcontextprotocol.io) (Model Context Protocol) server for Termux and Linux.

Dibs exposes your device to an AI client as a set of tools: run shell commands, read, write and edit files, fetch URLs, run long background jobs, inspect system state, and load your own tools as C++ plugins that are compiled automatically on startup.

> ⚠️ **Security:** Dibs grants full shell and filesystem access to whoever has its access token. Never share the MCP URL (it contains the token), never post it in screenshots or issues, and keep Dibs on `127.0.0.1` unless you really need remote access. See [Security](#security).

---

## Table of Contents

- [Features](#features)
- [Requirements](#requirements)
- [Build](#build)
- [Run](#run)
- [Terminal Control Panel](#terminal-control-panel)
- [Configuration](#configuration)
- [Remote Access](#remote-access)
- [Built-in Tools](#built-in-tools)
- [Goal Mode (dibs-claw)](#goal-mode-dibs-claw)
- [Bundled Extensions](#bundled-extensions)
- [Writing an Extension](#writing-an-extension)
- [Returning Images from an Extension](#returning-images-from-an-extension)
- [Testing the Server](#testing-the-server)
- [Security](#security)
- [Project Layout](#project-layout)
- [License](#license)

---

## Features

- **MCP over HTTP:** JSON-RPC 2.0 on `POST /mcp/<token>` (protocol versions `2025-06-18`, `2025-03-26` and `2024-11-05` are negotiated).
- **Always authenticated:** every request needs the access token, even on localhost.
- **Shell access:** run commands with a 60-second timeout, or start background jobs with no time limit.
- **Filesystem tools:** read (with line ranges), write, edit in place, list and find files.
- **Web fetching:** retrieve content from any HTTP/HTTPS URL.
- **Device info:** battery level, battery temperature, kernel, disk and memory usage.
- **Dev helpers:** recursive code search (`grep`) and crash backtraces (`gdb`).
- **Phone notifications:** a `notify` tool, plus an automatic notification when a long background job finishes.
- **Public link in one step:** optional Cloudflare quick tunnel, Cloudflare named tunnel, or ngrok static domain.
- **Safety guard:** refuses a few catastrophic shell commands (see [Security](#security)).
- **Auto-compiling extensions:** drop a `.cpp` file into `extensions/`, and Dibs builds and loads it. Rebuilds happen only when the source is newer than the `.so`.
- **Live extensions (no restart):** Dibs rescans `extensions/` every few seconds. New or edited extensions are built and loaded while Dibs runs, and deleted ones are removed.
- **Terminal control panel:** type commands in the Dibs window to see connected AIs, list tools, turn tools on or off, manage extensions and jobs.
- **One-command start:** `./run.sh` builds Dibs when needed and starts it. `./run.sh --setup` installs the required packages first.
- **Image results:** extensions can return images (for example a camera photo or a screenshot) to the AI client.

## Requirements

| Dependency | Purpose |
|---|---|
| C++17 compiler (`clang++` or `g++`) | Build Dibs and its extensions |
| CMake ≥ 3.14 | Build system |
| `git` + internet access | CMake downloads [cpp-httplib](https://github.com/yhirose/cpp-httplib) v0.15.3 on first configure |
| [nlohmann-json](https://github.com/nlohmann/json) | JSON handling |
| OpenSSL | HTTPS support for `fetch_url` (built into the bundled cpp-httplib when OpenSSL is found) |
| `gdb` *(optional)* | Used by the `debug_binary` tool |
| Termux:API app + `termux-api` package *(optional)* | Used by `notify`, `get_thermal`, `speak`, `phone_toolkit` |
| `cloudflared` *(optional)* | Public link via Cloudflare |
| `ngrok` *(optional)* | Public link via an ngrok static domain |

**Termux**

```bash
pkg install clang cmake git nlohmann-json openssl termux-api gdb
```

**Debian / Ubuntu**

```bash
sudo apt install build-essential clang cmake git nlohmann-json3-dev libssl-dev gdb
```

## Build

```bash
git clone https://github.com/ahmedgbx7-droid/dibs.git
cd dibs
mkdir build && cd build
cmake ..
make
```

The build needs no network access: [cpp-httplib](https://github.com/yhirose/cpp-httplib) is bundled in `third_party/`. Pass `-DDIBS_USE_SYSTEM_HTTPLIB=ON` to use a system copy instead.

### Install as a package

`sudo cmake --install build` (or `cmake --install build` with your own `-DCMAKE_INSTALL_PREFIX`) installs `bin/dibs` and the bundled extensions into `share/dibs/extensions`. When Dibs runs from an installed location, it keeps your extensions in `~/.dibs/extensions` and copies the bundled ones there on first run. A recipe for a Termux package is in [`packaging/termux`](packaging/termux).

## Run

The easiest way is the start script. It builds Dibs first when the program is missing or the source changed, then starts it:

```bash
./run.sh              # build if needed, then start
./run.sh --setup      # install the needed packages first (Termux or Debian/Ubuntu), then build and start
./run.sh --rebuild    # force a rebuild, then start
./run.sh --local      # any Dibs option is passed straight through
```

If `cmake` or a compiler is missing, the script tells you to run `./run.sh --setup`, which installs the packages with `pkg` (Termux) or `apt-get` (Debian/Ubuntu, using `sudo` when needed). You can also start the binary yourself:

```bash
./build/dibs
```

The default extensions folder is the `extensions/` folder next to the `build/` folder, wherever you start Dibs from. Set `DIBS_EXTENSIONS_DIR` to use another folder.

On start Dibs asks two questions (see [Remote Access](#remote-access)) and then prints a status block:

```
  ──────────────────────────────────────────────────────
  Dibs v1.3.7
  ──────────────────────────────────────────────────────
  Status      ● running
  Network     OFF  (this device only)
  Internet    OFF
  MCP URL     http://127.0.0.1:8080/mcp/<token>
  Token       <token>
  ──────────────────────────────────────────────────────
  The MCP URL (with token) is for the AI client only.
```

Point your MCP client at the **MCP URL**, token included. A token is generated automatically the first time and saved, so the URL stays the same on later runs.

## Terminal Control Panel

When Dibs runs in an interactive terminal, you can type commands in the same window after the status block:

| Command | What it does |
|---|---|
| `help` | List the commands. |
| `status` | Summary: version, uptime, network, active AIs, extensions, tools off, jobs. |
| `ai` | AIs that talked to Dibs in the last hour (name, IP, last seen). A filled dot means active in the last 5 minutes. |
| `tools` | All tools, on or off. |
| `disable <tool>` / `enable <tool>` | Hide a tool from the AI and refuse calls to it, or turn it back on. The choice is saved across restarts. |
| `ext` | Extensions currently loaded. |
| `ext reload` | Rescan the extensions folder now. |
| `jobs` | Background jobs. |
| `stop <id>` | Stop a background job. |
| `link` | Show the MCP links. |
| `token` | Show the access token. |
| `quit` | Stop Dibs. |

Notes:

- MCP has no permanent connection, so `ai` lists clients by their recent requests (name from `initialize`, plus IP), not by a live link. Entries disappear after an hour without activity.
- The panel appears only in an interactive terminal. If you start Dibs with `nohup` or in the background, it runs as a plain server without the panel.
- An AI client sees a newly loaded or enabled tool the next time it calls `tools/list`. You may need to refresh the connector on the AI side.
- Deleting only the `.so` file of an extension makes Dibs rebuild it from the `.cpp`. To remove an extension, delete both files.

## Configuration

Everything is optional. Settings come from environment variables, command-line flags, or the saved config file. `dibs --help` lists all flags.

### Environment variables

| Variable | Default | Description |
|---|---|---|
| `DIBS_HOST` | `127.0.0.1` | Address to bind to. Change only if you understand the [risks](#security). |
| `DIBS_PORT` | `8080` | Port to listen on. |
| `DIBS_TOKEN` | *(auto-generated)* | Your own access secret (minimum 16 characters). |
| `DIBS_HOME` | `~/.dibs` | Where Dibs keeps its token, config and job logs. |
| `DIBS_EXTENSIONS_DIR` | `extensions/` next to `build/` | Folder scanned for extensions. |
| `DIBS_CXX` | `clang++` | Compiler used to build extensions (for example `g++`). |
| `DIBS_TUNNEL_TOKEN` | none | Cloudflare named-tunnel token (see [Remote Access](#remote-access)). |
| `DIBS_PUBLIC_HOST` | none | Hostname of that Cloudflare named tunnel. |
| `DIBS_NGROK_DOMAIN` | none | Your ngrok static domain (for example `your-name.ngrok-free.dev`). |
| `DIBS_ALLOW_DANGEROUS` | unset | Set to `1` to turn the [safety guard](#security) off. |

Example:

```bash
DIBS_CXX=g++ DIBS_PORT=9000 ./dibs
```

### Command-line flags

| Flag | Effect |
|---|---|
| `--local` | This device only, no questions. |
| `--remote` | Allow devices on your network (same Wi-Fi). |
| `--tunnel` | Also open a public HTTPS link. |
| `--no-tunnel` | Never open a public link. |
| `--host <addr>` | Bind address (default `127.0.0.1`). |
| `--port <n>` | Port (default `8080`). |
| `--token <secret>` | Use your own access secret (minimum 16 characters). |
| `--reset-token` | Generate a new saved secret. |
| `--tunnel-token <tok>` | Cloudflare named-tunnel token (saved to the config file). |
| `--public-host <host>` | Hostname of that tunnel (saved to the config file). |
| `--ngrok-domain <host>` | ngrok static domain (saved to the config file). |

### Files Dibs writes

All of them live in `~/.dibs/` (or `$DIBS_HOME`), are created with mode `0600` (folders `0700`), and are **never part of this repository**:

| File | Content |
|---|---|
| `token` | The access token. |
| `config.json` | `tunnel_token`, `public_host`, `ngrok_domain` (only if you set them). |
| `disabled_tools.json` | Tools you turned off in the [control panel](#terminal-control-panel). Kept across restarts. |
| `jobs/` | Logs and metadata of background jobs. Finished jobs are deleted after 7 days. |

Dibs refuses to follow symlinks for these files and folders. A `token` or `config.json` that is a symlink, belongs to another user, or is readable by group/others is ignored (a new token is generated, the config is not loaded), so fix the permissions with `chmod 600` or delete the file.

## Remote Access

By default Dibs only listens on `127.0.0.1` (this device). When you start it in a terminal it asks two questions:

```
=== Dibs setup ===
Allow other devices on your network (same Wi-Fi) to use Dibs? [y/N]:
Open Dibs to the internet with a public HTTPS link? [y/N]:
```

Your answers are applied immediately. Nothing extra is started unless you answer yes, so the default run uses no additional memory. When Dibs is not run from a terminal (for example as a service), it does not ask and stays local-only unless you pass flags.

**1. Network access (same Wi-Fi / LAN).** Dibs binds to `0.0.0.0`. Use the printed address from the other device:

```
http://<device-ip>:8080/mcp/<token>
```

Find the IP with `ifconfig` or `ip addr`. The token can also be sent as `Authorization: Bearer <token>`. This is plain HTTP, so use it only on networks you trust.

**2. Internet link (public HTTPS).** Cloud clients such as claude.ai connect from Anthropic's servers, not from your device, so they can only reach a public HTTPS address. A local address like `127.0.0.1` or a LAN IP cannot work for them. Clients running on the same device or computer (Claude Desktop, Claude Code) can use `http://127.0.0.1:8080/mcp/<token>` directly with no tunnel.

Dibs can start the tunnel for you. It runs as a child process and stops when Dibs stops.

### Option A: Cloudflare quick tunnel (free, no account)

```bash
pkg install cloudflared      # Termux (or see the cloudflared releases page)
./dibs --tunnel
```

Dibs prints a public URL like `https://random-words.trycloudflare.com/mcp/<token>`. **The link changes on every start.**

### Option B: Cloudflare named tunnel (fixed link)

Create a named tunnel in your Cloudflare account, then:

```bash
./dibs --tunnel --tunnel-token <YOUR_CLOUDFLARE_TUNNEL_TOKEN> --public-host dibs.example.com
```

The tunnel token is saved to `~/.dibs/config.json` (mode `0600`) so later runs only need `./dibs --tunnel`.

### Option C: ngrok static domain (fixed link)

1. Install the `ngrok` CLI and create a free static domain in your ngrok dashboard.
2. Give the ngrok CLI **your own authtoken**, once:

   ```bash
   ngrok config add-authtoken <YOUR_NGROK_AUTHTOKEN>
   ```

   > 🔑 **Your ngrok authtoken goes here, in ngrok's own config on your machine. It is not stored in Dibs and it is not included in this repository.** Never commit it. If you ever pasted it somewhere public, revoke it in the ngrok dashboard and create a new one.
3. Start Dibs with your domain:

   ```bash
   ./dibs --tunnel --ngrok-domain your-name.ngrok-free.dev
   ```

On Termux, Dibs starts ngrok through `termux-chroot` automatically when it is installed. The domain is saved to `~/.dibs/config.json`, and the link `https://your-name.ngrok-free.dev/mcp/<token>` never changes.

> **Keep the full link private.** Anyone who has it can control your device.

## Built-in Tools

| Tool | Arguments | Description |
|---|---|---|
| `run_command` | `command` | Run a shell command (60 s timeout, stdout and stderr combined). Very long output is shortened, keeping the first 10 KB and the last 30 KB. |
| `read_file` | `path`, `start_line`, `end_line`, `max_chars` *(optional)* | Read a file, or only a 1-based line range. Output is cut at `max_chars` (default 50000, allowed 1000 to 500000) and says how to continue. |
| `write_file` | `path`, `content` | Write (overwrite) a file. |
| `edit_file` | `path`, `old_str`, `new_str`, `replace_all` *(optional)* | Replace exact text without rewriting the whole file. `old_str` must match exactly once unless `replace_all` is true. |
| `list_dir` | `path` | List a directory. |
| `find_files` | `pattern`, `path`, `max_depth`, `max_results` *(optional)* | Find files and folders by name pattern (for example `*.cpp`), case-insensitive. Defaults: `path` `.`, `max_depth` 10, `max_results` 200. |
| `search_code` | `path`, `pattern` | Recursive `grep -rn`. |
| `fetch_url` | `url` | HTTP/HTTPS GET (5 s connect, 10 s read timeout). Returns the body on status 200, otherwise an error. Only `http://` and `https://` URLs to public hosts are allowed (see [Security](#security)), TLS certificates are verified, and the response is capped at 4 MiB. |
| `start_job` | `command`, `cwd`, `notify` *(optional)* | Run a command in the background with **no time limit** (max 16 running at once). Sends a phone notification when it ends (automatic for jobs that ran 30 s or more; set `notify` to force on or off). Output goes to `~/.dibs/jobs/`. |
| `job_status` | `id`, `tail_lines`, `offset`, `wait_seconds` *(optional)* | Check a background job and read its output. `tail_lines` defaults to 30 (max 500); `wait_seconds` waits up to 30 s for the job to finish. |
| `stop_job` | `id`, `force` *(optional)* | Stop a background job. |
| `list_jobs` | none | List background jobs. |
| `notify` | `message`, `title` *(optional)* | Show a phone notification (Termux:API). |
| `get_battery` | none | Battery percentage from `/sys/class/power_supply/battery/capacity`. |
| `get_thermal` | none | Battery temperature in °C via `termux-battery-status` (Termux:API reports the battery, not the CPU). |
| `sys_info` | none | `uname`, disk usage of `/data`, and memory usage. |
| `debug_binary` | `binary_path`, `args` *(optional)* | Run a binary under `gdb` and return the backtrace on a crash. `args` is split into plain words (quotes and backslashes work); shell operators, pipes and expansions are not interpreted. |

Every tool above, and every extension tool, takes two arguments: `goal` (required) and `max_steps` (optional). They drive [goal mode](#goal-mode-dibs-claw). There is no separate tool for it.

> `get_battery` and `sys_info` read Android/Linux paths. On some devices these may be unavailable or need different permissions. `notify` and `get_thermal` need the Termux:API app and `pkg install termux-api`.

## Goal Mode (dibs-claw)

An MCP server only answers when it is called, so it cannot make your AI keep going by itself. Some AI clients stop after a single tool call and wait for you. Goal mode helps with that, with **no extra AI, no API key and no extra cost**: Dibs runs the tool normally and adds a short reminder at the end of the result, telling the AI to continue with the next tool or, on the last step, to stop and summarize.

There is no extra tool for it. Every tool call (built-in or extension) takes a `goal`:

```json
{"name": "run_command", "arguments": {"command": "grep -rn TODO .", "goal": "find every TODO in this repo and list them with file:line", "max_steps": 15}}
```

| Argument | Description |
|---|---|
| `goal` *(string, required)* | The task, in plain text. Pass the same text on every call of the task. The tool schema marks it as required. If a client leaves it out anyway, the tool still runs and the result asks for the goal on the next call. |
| `max_steps` *(integer, optional)* | Default 20, capped at 50. Dibs counts the calls that carry the same `goal`. On the last step the reminder says to stop and report. |

What it does and does not do:

- The reminder is only text at the end of the result. **The AI client still decides** whether to follow it, so it is a nudge, not a guarantee.
- `goal` and `max_steps` are removed before the tool runs, so tools and extensions never see them.
- Step counts are kept in memory only, per `goal` text, and are forgotten after an hour without calls or when Dibs restarts.
- The [safety guard](#security) works exactly as in a normal call.

## Bundled Extensions

Extensions are extra tools loaded from the top level of the `extensions/` folder. Dibs rescans the folder every few seconds, so you can add, edit or delete extensions while Dibs is running. A file that fails to compile is not retried until it changes.

Extensions are native code, so Dibs only loads them from a real folder (not a symlink) that is not writable by group or others, and only regular files (not symlinks) with the same restriction. If the folder is unsafe, Dibs prints `Refusing extensions directory` and loads nothing; if a single file is unsafe, that file is skipped, or unloaded if it was already running. Fix it with `chmod go-w extensions extensions/*`. The ones included in this repository:

| Tool name | Source | Description |
|---|---|---|
| `get_time` | `extensions/time.cpp` | Current system date and time. |
| `speak` | `extensions/speak.cpp` | Speak text aloud with Termux text-to-speech. Args: `{text}`. |
| `phone_toolkit` | `extensions/dibs_phone_toolkit.cpp` | Device info, battery, clipboard, notifications, camera, location and sensors via Termux:API. Actions: `device_info`, `battery`, `clipboard_get`, `clipboard_set`, `notify`, `camera`, `location`, `sensors`. Call with `{"action": "help"}` for examples. |
| `send_notification` | `extensions/examples/notification.cpp` | Example extension. Sends an Android notification. It is not loaded by default: Dibs does not scan subfolders, so copy it up into `extensions/` to use it. |

## Writing an Extension

An extension is a single `.cpp` file that exports three C functions:

```cpp
#include <string>
#include <nlohmann/json.hpp>

// Tool name: lowercase letters, digits, "_" and "-" only.
extern "C" const char* dibs_extension_name() { return "hello"; }

// Description shown to the AI. Explain what the tool does and its arguments.
extern "C" const char* dibs_extension_desc() {
    return "Greets a person. Args: {\"name\": string}";
}

// Receives the arguments as a JSON string and returns the result text.
extern "C" const char* dibs_extension_exec(const char* args_json) {
    static std::string response;   // must outlive the call
    try {
        auto args = nlohmann::json::parse(args_json ? args_json : "{}");
        response = "Hello, " + args.value("name", "world") + "!";
    } catch (const std::exception& e) {
        response = std::string("Error: ") + e.what();
    }
    return response.c_str();
}
```

1. Save it as `extensions/hello.cpp`.
2. Restart Dibs. It compiles `hello.so` automatically and loads it.
3. The tool `hello` now appears in `tools/list`.

**Rules and tips**

- The returned pointer must stay valid after the function returns. Use a `static std::string`.
- Tool names must match `[a-z0-9_-]+`, otherwise the extension is skipped.
- **Always quote user input before putting it in a shell command.** See `speak.cpp` and `examples/notification.cpp` for a safe `shell_quote` helper.
- Compile errors are printed to the server's stderr; a failed extension is skipped and the server keeps running.
- To compile manually: `clang++ -std=c++17 -shared -fPIC -O2 hello.cpp -o hello.so`
- Extensions run **inside the Dibs process** with full privileges. Only load code you trust.

## Returning Images from an Extension

Return a JSON object with a `_dibs_mcp_content` array. Dibs validates it and forwards it to the client:

```json
{
  "_dibs_mcp_content": [
    { "type": "text",  "text": "Screenshot captured." },
    { "type": "image", "data": "<base64>", "mimeType": "image/png" }
  ],
  "_dibs_is_error": false
}
```

Only `text` items and `image/*` items are accepted. See the `camera` action in `dibs_phone_toolkit.cpp` for a complete example.

## Testing the Server

Every request needs the token. It is saved in `~/.dibs/token`.

List the available tools:

```bash
TOKEN=$(cat ~/.dibs/token)
curl -s http://127.0.0.1:8080/mcp/$TOKEN \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/list"}'
```

Call a tool:

```bash
curl -s http://127.0.0.1:8080/mcp/$TOKEN \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"run_command","arguments":{"command":"uname -a"}}}'
```

A request without the right token gets `401 Unauthorized`.

## Security

Dibs is a remote-control tool by design. Treat it accordingly.

**What Dibs does to protect you**

- **Default bind is `127.0.0.1`.** Only apps on the same device can reach it.
- **A token is always required**, locally and remotely. It is 64 hex characters from `/dev/urandom`, compared in constant time, and sent either in the URL path or as `Authorization: Bearer`.
- **Brute-force throttling:** after 10 failed attempts within 60 seconds from the same client address, Dibs answers `429` to that address until the window clears. Other clients are not locked out by someone else's bad guesses.
- **Browser requests are rejected.** Any request carrying an `Origin` header gets `403`, and no CORS headers are sent, so a web page cannot talk to Dibs.
- **Host allow-list** against DNS rebinding: `localhost`, IP addresses, `*.trycloudflare.com`, and the hosts you configured with `--public-host` / `--ngrok-domain`.
- **POST only.** Other methods on `/mcp` get `405`; a `Content-Type` other than `application/json` (parameters such as `; charset=utf-8` are fine) gets `415`; bodies are limited to 16 MB; any other path gets `404`.
- **Private files:** the token, config and job logs are created with mode `0600` in a `0700` folder, without following symlinks. A token or config file with unsafe ownership or permissions is not used.
- **Extensions are loaded only from a safe folder:** a real directory that group and others cannot write to, and only regular files with the same property (see [Bundled Extensions](#bundled-extensions)). Compiled copies are cached in a private `0700` folder.
- **`fetch_url` is limited to the public internet.** Only `http`/`https`, no credentials in the URL, and the host must resolve to a public address: loopback, private (RFC 1918), link-local, carrier-grade NAT, multicast, unique-local IPv6, 6to4/NAT64 and the usual cloud metadata names (`localhost`, `*.local`, `*.internal`) are refused. TLS certificates are verified and the response is capped at 4 MiB.
- **`debug_binary` does not go through a shell** for its `args`: they are split into words and each one is quoted.
- **Safe file writes:** `edit_file` writes to a unique temporary file created with `mkstemp`, flushes it to disk and renames it over the original, keeping the original file mode.
- **Safety guard** (always on, no setup): refuses a few catastrophic shell commands, namely recursive delete or recursive `chmod`/`chown`/`chgrp` on `/`, your home, or system folders, `mkfs`, `dd` writing to a device, writes straight to disk devices, and fork bombs. It checks `run_command` and `start_job` only, not extensions or `write_file`. It is a seatbelt, not a sandbox. Set `DIBS_ALLOW_DANGEROUS=1` to turn it off.

**What you still need to know**

- **Whoever has the token has your device:** arbitrary commands as your user, your files, and (with extensions) camera, clipboard and location. Treat the MCP URL like a password.
- **Keep secrets out of Git.** The token, your tunnel tokens and your ngrok authtoken live outside this repository (`~/.dibs/`, ngrok's own config). Never commit them. If one leaks, rotate it: `./dibs --reset-token` for the Dibs token; revoke the tunnel token or ngrok authtoken in its dashboard.
- The startup banner prints the full MCP URL, so do not share your terminal or screenshots of it.
- LAN access is plain HTTP. Do not enable it on untrusted networks. If you must expose Dibs beyond localhost, prefer a tunnel (Cloudflare, ngrok), an SSH tunnel, WireGuard or Tailscale.
- **Extensions run inside the Dibs process** with full privileges. Only load code you trust.

## Project Layout

```
dibs/
├── CMakeLists.txt
├── LICENSE
├── README.md
├── run.sh                        # build if needed, then start
├── third_party/httplib/          # bundled cpp-httplib (MIT)
├── packaging/termux/             # Termux package recipe
├── src/
│   └── main.cpp                  # MCP server and built-in tools
└── extensions/
    ├── time.cpp                  # get_time
    ├── speak.cpp                 # speak
    ├── dibs_phone_toolkit.cpp    # phone_toolkit
    └── examples/
        └── notification.cpp      # example extension
```

Compiled `.so` files, logs and the `build/` directory are git-ignored.

## License

Dibs is released under the [GNU General Public License v3.0](LICENSE).

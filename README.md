# f-chat

Minimal agentic coding TUI (C++20, FTXUI) for OpenAI-compatible endpoints —
[vLLM](https://docs.vllm.ai), [llama.cpp](https://github.com/ggml-org/llama.cpp), and local
[ollama](https://ollama.com).

<img width="1352" height="843" alt="image" src="https://github.com/user-attachments/assets/84bf3cf1-b54f-4e93-af8d-0a20350170bd" />
<img width="1354" height="843" alt="image" src="https://github.com/user-attachments/assets/8c558a08-87dc-4e8e-a428-65269aa3d902" />



## Features

- **5 built-in tools**: `read_file`, `edit_file`, `write_file`, `run_shell`, and `web_search` (up to 40 tool rounds per turn, configurable)
- **Safety & diff preview**: approval modal (`Allow / Allow all / Deny`) with red/green unified diff before mutating files or running shell commands; `/yolo` or `--yolo` to auto-approve
- **Repo & context awareness**: auto-loads `AGENTS.md`, injects `cwd` + git branch/status +
  current date/time (local, offset, UTC) + approval mode + model id into the system prompt,
  `@path/to/file` prompt mentions, header token counter, and `/compact`
- **Streaming & markdown**: SSE streaming with live reasoning display (`Ctrl+T`) and wrapped markdown rendering
- **Sessions & subagent mode**: auto-saves sessions to `~/.local/share/f-chat/sessions/`, `/save`,
  `/resume` (alias `/load`), and a scriptable `-p` headless run with named sessions (`-s ID`),
  `--json` result envelopes, `--cwd`/`--config` isolation, tool allow/deny lists, and `--timeout`
  — see [Headless / subagent mode](#headless--subagent-mode)
- **Input ergonomics**: `↑`/`↓` prompt history, `Ctrl+E` to compose in `$EDITOR`, `/copy` (OSC 52 clipboard), `/diff`, `/models`, `/remote` ↔ `/ollama`
- **Ctrl+P settings palette**: one interactive menu for every setting — model picker,
  endpoint/API keys, max tokens/temperature, per-tool enable/disable, shell timeout,
  search depth, auto-approve, reasoning, rebindable shortcuts, sessions, and `Ctrl+D`
  save to `config.json`.
  Filter rows by typing, adjust with `←/→`, pick with Enter, click or wheel with the mouse.

## Build

Requires: `cmake` ≥ 3.24, a C++20 compiler (g++ 11+), `git`, `libssl-dev`.
Dependencies (FTXUI, cpp-httplib, nlohmann/json) are fetched by CMake and statically linked
into the binary — the only dynamic system libraries are libc/libstdc++ (and `libz`).
Prebuilt binaries for Linux (x86_64) and macOS (arm64) are attached to each GitHub release.

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/f-chat
```

## Configuration

`~/.config/f-chat/config.json` (all keys optional):

```json
{
  "endpoint": "http://localhost:8000/v1",
  "model": "auto",
  "api_key": "",
  "ollama_endpoint": "http://localhost:11434/v1",
  "tavily_api_key": "",
  "show_reasoning": true,
  "yolo": false,
  "max_tool_rounds": 40,
  "max_tokens": 0,
  "temperature": -1,
  "thinking_level": "auto",
  "shell_timeout_sec": 60,
  "search_max_results": 5,
  "tools_enabled": true,
  "disabled_tools": ["web_search"],
  "system_prompt": "…",
  "keys": {"menu": "Ctrl+P", "editor": "Ctrl+E", "reasoning": "Ctrl+T", "model": "Ctrl+O"}
}
```

Every key can be edited from the `Ctrl+P` palette (saved with `Ctrl+D`); the file is created `0600` since it may hold API keys.

`endpoint` is the *primary* backend (the `/remote` command switches to it) and defaults to
`http://localhost:11434/v1`; `ollama_endpoint` is the local fallback used by `/ollama`. Point
`endpoint` at your own vLLM/llama.cpp server to make `/remote` useful — set it in the palette
under **primary endpoint**, or export `FCHAT_URL`. Never commit a config file that contains
`api_key` or `tavily_api_key`.

Env overrides: `FCHAT_URL`, `FCHAT_MODEL`, `FCHAT_API_KEY`, `TAVILY_API_KEY`. Prefer these over
the `--key`/`--tavily` flags, which are visible in `ps` output and shell history.

### What leaves your machine

Each turn's system prompt includes the working directory, the git branch and a short `git status`,
the local timezone, the model id, and the approval mode, plus the content of any `AGENTS.md` found
upwards from `cwd` and any `@path/to/file` mentions you add. Prompts and tool output are sent to
whichever `endpoint` you configure — treat it as a trust boundary.

## Headless / subagent mode

`-p` runs one turn with the full tool loop and exits — usable as a subagent from
another program (see `--help` for the full list):

```sh
f-chat --yolo --allow-tools read_file,edit_file --max-rounds 12 \
       --json --session fix-123 -p "Fix the off-by-one in src/parser.cpp"
```

- **Sessions**: `-s/--session ID` names the session (created if absent, continued if
  present); `-r/--resume ID` requires it to exist; `-c` resumes the newest for `$PWD`;
  `--list-sessions [--all]` lists them (TSV, or `--json`).
- **Isolation**: `--config PATH` loads *and* saves another config file; `--cwd DIR`
  moves the whole workspace (tools, git context, sessions); `--system-prompt` /
  `--append-system-prompt` override the persona.
- **Tool scoping**: `--no-tools`, `--allow-tools LIST` (wins), `--deny-tools LIST`.
- **Budgets**: `--max-rounds N`, `--timeout SEC` (wall clock), `--max-tokens N`,
  `--temperature F`, `--thinking-level LEVEL` (`auto|none|minimal|low|medium|high|xhigh|max`;
  `auto` lets the endpoint decide).
- **Output**: `--json` prints one envelope (`ok`, `exit_code`, `stop_reason`,
  `finish_reason`, `session`, `model`, `endpoint`, `thinking_level`, `rounds`, `tool_calls`,
  `denials`, `usage`, `content`);
  `-q` silences `[tool]` progress; `--usage` and `--print-session-id` add stderr lines.
  Assistant text → stdout, diagnostics → stderr, so pipes stay clean.
- **Approvals**: without `--yolo` it asks `/dev/tty` and denies when there is none;
  `--explain-denials` tells the model why, `--exit-on-denial` stops the run instead.

Exit codes: `0` ok · `1` API error · `2` bad session · `3` denied · `4` max-rounds ·
`124` timeout · `130` canceled (also on `SIGINT`).

CLI: `--url`, `--model`, `--key`, `--tavily`, `--config`, `--cwd`, `-p/--prompt`,
`-c/--continue`, `-r/--resume`, `-s/--session`, `--list-sessions`, `--all`, `--yolo`,
`--max-rounds`, `--timeout`, `--no-tools`, `--allow-tools`, `--deny-tools`,
`--system-prompt`, `--append-system-prompt`, `--max-tokens`, `--temperature`,
`--thinking-level`,
`--json`, `-q/--quiet`, `--usage`, `--print-session-id`, `--explain-denials`,
`--exit-on-denial`, `--stdin-as-file`, `--list-models`, `-h/--help`.

## Keys & Commands

| Key | Action |
|---|---|
| `Enter` | send |
| `Esc` | stop stream/tool · close popup |
| `↑` / `↓` | prompt history |
| `Ctrl+P` | settings palette (or `/settings`) |
| `Ctrl+E` | compose prompt in `$EDITOR` |
| `Ctrl+T` | show/hide reasoning |
| `Ctrl+O` | cycle model |
| `Ctrl+C` | stop (when busy) / quit |
| `PgUp/PgDn`, wheel | scrollback |

Inside the palette: `↑/↓` move · `←/→` adjust · `Enter` open · type to filter · `Ctrl+D` save · `Esc` back/close · click rows with the mouse.

Slash commands: `/help /settings /yolo /compact /save /resume /diff /copy /model /models /prompt /remote /ollama /reasoning /clear /quit`.

## Licenses

MIT — see [LICENSE](LICENSE). f-chat links against three MIT-licensed libraries that CMake
downloads at build time: [FTXUI](https://github.com/ArthurSonzogni/FTXUI) (MIT, Arthur Sonzogni),
[nlohmann/json](https://github.com/nlohmann/json) (MIT, Niels Lohmann), and
[cpp-httplib](https://github.com/yhirose/cpp-httplib) (MIT, yhirose). Their full notices are in
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

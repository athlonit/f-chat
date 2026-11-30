# Security Policy

f-chat is a terminal coding agent with direct filesystem and shell access. This document states
what is considered a security issue, what the trust boundaries are, and how to report a problem.

## Reporting a vulnerability

Open a [private security advisory](https://github.com/athlonit/f-chat/security/advisories/new)
rather than a public issue. Expect a response within a few days; this is a small personal project,
so there is no formal embargo process, but fixed releases are tagged.

Do **not** file public issues for credential leaks, RCE chains, or anything that puts a running
instance at risk.

## Scope: what is and is not a vulnerability

f-chat deliberately gives the model real tools. The approval prompt is a **confirmation step, not a
sandbox** — that distinction defines the scope.

### In scope (please report)

- Secrets or personal data leaking into the public repository, into logs, or into session files.
- Any way a tool call bypasses the approval prompt without the user having opted in.
- Command / path injection reachable from model output or from untrusted fetched web content.
- File permission problems on `config.json` or session files (they may hold API keys and
  transcripts).
- TLS verification regressions: certificate checking must never be disabled
  (`HTTPLIB_REQUIRE_OPENSSL` is set in `CMakeLists.txt` on purpose).
- Crashes/memory corruption in HTTP, SSE, JSON, or HTML parsing on untrusted input.

### Out of scope / by design

- **`--yolo` and `/yolo` run arbitrary commands.** `run_shell` hands the command string to a shell
  with no deny-list; that is the documented purpose. If you can auto-approve, you can run
  anything your user account can. Use `--allow-tools` / `--deny-tools` to narrow a run instead of
  reaching for `--yolo`.
- **Prompt injection leading to a tool call that the user then approves.** The human in the loop
  is the control. Injection that gets a tool call approved *without* the user understanding what
  it does is in scope; injection that only produces a proposal is not.
- **`cwd`, git branch, a short `git status`, the timezone, model id, and approval mode are sent to
  the configured endpoint** as part of the system prompt, along with `AGENTS.md` and any
  `@path/to/file` mentions. This is documented behaviour — see "What leaves your machine" in the
  README. Treat the endpoint you configure as a trust boundary; do not point `endpoint` at a third
  party's server for a private repository.
- **Session transcripts contain everything a session saw**, including file contents and shell
  output. Sessions live under `$XDG_DATA_HOME/f-chat/sessions/` (default
  `~/.local/share/f-chat/sessions/`) and are not published anywhere.
- **`--key` / `--tavily` are visible in `ps` and shell history.** This is a known trade-off for
  scriptability. Prefer `FCHAT_API_KEY` / `TAVILY_API_KEY` or `config.json`.
- `web_search` without a Tavily key scrapes DuckDuckGo Lite. Use a Tavily key if you care about
  politeness or rate limits, and do not enable `web_search` in unattended automation.

## Hardening recommendations

- Keep `config.json` at `0600` (f-chat chmods it after writing) and never commit it — `config.json`,
  `.env*`, and `sessions/` are gitignored.
- Run against `localhost` (ollama, vLLM, llama.cpp) when working on private code.
- For unattended/headless runs (`-p`), always pass `--allow-tools` with the narrowest set, plus
  `--cwd` pointing at a throwaway checkout and `--timeout` as a budget.
- Review the diff in the approval modal before approving `edit_file`/`write_file`.

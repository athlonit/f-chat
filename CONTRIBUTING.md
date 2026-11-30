# Contributing to f-chat

Thanks for taking an interest. f-chat is a deliberately small codebase — the goal is a capable
agentic coding TUI in a few thousand lines of C++20 with no dependency bloat. Most changes that
make it *better* but also *bigger* will not be a good fit.

## Building

Requires `cmake` ≥ 3.24, a C++20 compiler (g++ 11+ / clang 14+), `git`, and `libssl-dev`.
Dependencies (FTXUI, cpp-httplib, nlohmann/json) are fetched by CMake.

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/f-chat
```

The build compiles with `-Wall -Wextra`; please keep new code warning-free.

## Conventions that matter

These are the load-bearing rules. `AGENTS.md` at the repo root carries the same guidance because
f-chat loads it as its own contributor context when working on itself.

- **UI**: every interactive picker, menu, list, and settings-style feature goes through the
  existing `SettingsPanel` palette (`src/settings.hpp` / `src/settings.cpp`) — sections,
  type-to-filter, right-aligned metadata, keyboard *and* mouse navigation, consistent modal
  styling. Do not add a separate dialog widget.
- **Config symmetry**: every persisted `Config` key must be editable from the `Ctrl+P` palette
  *and* written by `Config::save()` in `src/config.cpp`. Adding a key to one and not the other is
  a bug.
- **Size and speed**: O(1) per-frame UI rendering, no new dependencies unless they replace
  something we already do by hand.
- **No comment noise**: comments explain *why* (cache behaviour, kernel quirks), never *what*.

## The headless CLI is a public contract

Other programs drive f-chat as a subagent via `-p`, so its output contract is stable:

- stdout is assistant text only; `[tool]` / `[attached]` / `[denied]` diagnostics go to stderr.
- `--json` prints exactly one envelope (`ok`, `exit_code`, `stop_reason`, `finish_reason`,
  `session`, `rounds`, `tool_calls`, `denials`, `usage`, `content`).
- Exit codes: `0` ok · `1` API error · `2` bad session · `3` denied · `4` max-rounds ·
  `124` timeout · `130` canceled.
- Headless mode must never write the config file.

New CLI flags need all three: the `Opts` parser in `src/main.cpp`, the `--help` text, and the CLI
list in the README.

## Pull requests

- Keep them focused; one behaviour change per PR.
- Describe *why* the change helps, not just which files moved.
- If you change CLI flags, slash commands, config keys, or exit codes, update the README in the
  same commit — those are user-facing docs.
- There is no test suite yet. For pure logic (`Keybinds::parse`, URL parsing, markdown rendering),
  a focused test or a short note on how you verified the change is very welcome.

## Before opening an issue

Check `--help` and the README first: most "missing" features exist as a flag or slash command.
For anything security-related, see SECURITY.md and use a private advisory instead.

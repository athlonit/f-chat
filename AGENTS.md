This is a minimal, non-bloated C++20/FTXUI agentic coding TUI that talks to any
OpenAI-compatible endpoint (vLLM, llama.cpp, ollama).

## UI & Feature Guidelines
- All interactive pickers, menus, lists, and settings-style features MUST be built using the built-in `SettingsPanel` palette UI (`src/settings.hpp` / `src/settings.cpp`) — with sections, type-to-filter, right-aligned metadata, keyboard/mouse navigation, and consistent modal styling — rather than ad-hoc dialogs or separate menu widgets.
- Keep code size minimal, fast, and non-bloated (O(1) per-frame UI rendering, no unnecessary dependencies).
- Every persisted `Config` key must be editable from the palette AND written by `Config::save()`.

## Headless / subagent contract (`-p`)
The CLI is a public interface: other programs drive f-chat as a subagent, so keep it stable —
stdout = assistant text only; `[tool]`/`[attached]`/`[denied]` diagnostics on stderr;
`--json` prints one envelope (`ok`, `exit_code`, `stop_reason`, `finish_reason`, `session`,
`rounds`, `tool_calls`, `denials`, `usage`, `content`). Exit codes: 0 ok, 1 API error,
2 bad session, 3 denied, 4 max-rounds, 124 timeout, 130 canceled. New CLI flags belong in
`Opts` + `--help` + the README CLI list, and headless must never write the config file.

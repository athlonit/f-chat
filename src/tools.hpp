#pragma once
#include <string>
#include <vector>

#include "api.hpp"
#include "config.hpp"
#include "http.hpp"
#include <nlohmann/json.hpp>

// Names of all built-in tools, in schema order.
const std::vector<std::string>& tool_names();

// OpenAI function-calling schema for the built-in tools, with the ones
// disabled in `cfg` filtered out.
nlohmann::json all_tools_schema(const Config& cfg = Config{});

// True for tools that mutate files or execute shell commands.
bool tool_needs_approval(const std::string& name);

struct ToolPreview {
  std::string title;    // e.g. "edit_file: src/main.cpp"
  std::string summary;  // short 1-line description
  std::string diff;     // optional unified diff or command preview
};

ToolPreview preview_tool_call(const ToolCall& tc);

struct ToolExecResult {
  std::string output;   // returned to the model as role=tool content
  std::string summary;  // 1-line summary for transcript
  std::string diff;     // optional diff for transcript
  bool ok = true;
};

ToolExecResult execute_tool(const ToolCall& tc, const Config& cfg,
                            const CancelToken& cancel);

// Compact unified diff between two strings (lines prefixed with ' ', '-', '+', '@@').
std::string simple_unified_diff(const std::string& old_text,
                                const std::string& new_text, int context = 2);

// Workspace context (cwd, git branch/status, AGENTS.md) for the system prompt.
std::string build_workspace_context();

// Volatile session facts (local/UTC date+time, approval mode, model) for the
// system prompt. Rebuild per turn so long sessions don't go stale.
std::string build_runtime_context(bool auto_approve, const std::string& model);

// Expand @path/to/file tokens in a user prompt by appending file contents.
std::string expand_file_mentions(const std::string& prompt,
                                 std::vector<std::string>* attached = nullptr);

// Run a quick read-only git command and return trimmed stdout.
std::string run_quick_cmd(const std::string& cmd, int max_bytes = 8192);

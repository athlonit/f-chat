#include "tools.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

#include "search.hpp"

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr size_t kMaxReadBytes = 32 * 1024;
constexpr int kMaxReadLines = 400;
constexpr size_t kMaxShellBytes = 32 * 1024;

std::vector<std::string> split_lines(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream iss(s);
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    out.push_back(std::move(line));
  }
  return out;
}

bool read_entire_file(const std::string& path, std::string& out, std::string& err) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    err = "cannot open file: " + path;
    return false;
  }
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

std::string truncate_middle(const std::string& s, size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  size_t half = max_bytes / 2;
  return s.substr(0, half) + "\n... [truncated " +
         std::to_string(s.size() - max_bytes) + " bytes] ...\n" +
         s.substr(s.size() - half);
}

int count_lines(const std::string& s) {
  if (s.empty()) return 0;
  return static_cast<int>(std::count(s.begin(), s.end(), '\n')) +
         (s.back() == '\n' ? 0 : 1);
}

json parse_args(const std::string& raw) {
  try {
    return json::parse(raw);
  } catch (...) {
    return json::object();
  }
}

struct ShellResult {
  int exit_code = -1;
  bool timed_out = false;
  bool canceled = false;
  std::string output;
};

ShellResult run_bash(const std::string& command, int timeout_sec,
                     const CancelToken& cancel) {
  ShellResult res;
  int pipefd[2];
  if (pipe(pipefd) != 0) {
    res.output = "pipe() failed";
    return res;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    res.output = "fork() failed";
    return res;
  }

  if (pid == 0) {
    // Child: new process group so we can kill the whole tree on cancel/timeout.
    setpgid(0, 0);
    close(pipefd[0]);
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[1]);
    // Redirect stdin from /dev/null so interactive prompts don't hang.
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      close(devnull);
    }
    execl("/bin/bash", "bash", "-c", command.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }

  close(pipefd[1]);
  fcntl(pipefd[0], F_SETFL, O_NONBLOCK);

  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
  char buf[4096];
  bool eof = false;

  while (!eof) {
    if (cancel.canceled()) {
      res.canceled = true;
      kill(-pid, SIGTERM);
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      res.timed_out = true;
      kill(-pid, SIGTERM);
      break;
    }
    pollfd pfd{pipefd[0], POLLIN, 0};
    int pr = poll(&pfd, 1, 100);
    if (pr > 0) {
      ssize_t n = read(pipefd[0], buf, sizeof(buf));
      if (n > 0) {
        if (res.output.size() < kMaxShellBytes * 4) res.output.append(buf, n);
      } else if (n == 0) {
        eof = true;
      }
    } else if (pr < 0 && errno != EINTR) {
      break;
    }
  }
  close(pipefd[0]);

  int status = 0;
  if (res.canceled || res.timed_out) {
    // Give process group 300ms to exit cleanly, then SIGKILL.
    bool reaped = false;
    for (int i = 0; i < 6; ++i) {
      if (waitpid(pid, &status, WNOHANG) == pid) {
        reaped = true;
        break;
      }
      usleep(50000);
    }
    if (!reaped) {
      kill(-pid, SIGKILL);
      waitpid(pid, &status, 0);
    }
  } else {
    waitpid(pid, &status, 0);
  }

  if (WIFEXITED(status))
    res.exit_code = WEXITSTATUS(status);
  else if (WIFSIGNALED(status))
    res.exit_code = 128 + WTERMSIG(status);
  return res;
}

}  // namespace

const std::vector<std::string>& tool_names() {
  static const std::vector<std::string> names = {
      "read_file", "edit_file", "write_file", "run_shell", "web_search"};
  return names;
}

nlohmann::json all_tools_schema(const Config& cfg) {
  json all = json::array({
      {{"type", "function"},
       {"function",
        {{"name", "read_file"},
         {"description",
          "Read a file with 1-based line numbers. Use start_line and end_line "
          "for large files."},
         {"parameters",
          {{"type", "object"},
           {"properties",
            {{"path", {{"type", "string"}, {"description", "Path to file"}}},
             {"start_line",
              {{"type", "integer"}, {"description", "1-based start line"}}},
             {"end_line",
              {{"type", "integer"}, {"description", "1-based end line (inclusive)"}}}}},
           {"required", json::array({"path"})}}}}}},
      {{"type", "function"},
       {"function",
        {{"name", "edit_file"},
         {"description",
          "Replace an exact unique string in a file. old_str must match "
          "verbatim (including whitespace) and occur exactly once."},
         {"parameters",
          {{"type", "object"},
           {"properties",
            {{"path", {{"type", "string"}, {"description", "Path to file"}}},
             {"old_str", {{"type", "string"}, {"description", "Exact text to replace"}}},
             {"new_str", {{"type", "string"}, {"description", "Replacement text"}}}}},
           {"required", json::array({"path", "old_str", "new_str"})}}}}}},
      {{"type", "function"},
       {"function",
        {{"name", "write_file"},
         {"description",
          "Create or overwrite a file with the given content (creates parent "
          "directories automatically)."},
         {"parameters",
          {{"type", "object"},
           {"properties",
            {{"path", {{"type", "string"}, {"description", "Path to file"}}},
             {"content", {{"type", "string"}, {"description", "Full file contents"}}}}},
           {"required", json::array({"path", "content"})}}}}}},
      {{"type", "function"},
       {"function",
        {{"name", "run_shell"},
         {"description",
          "Run a bash command in the current working directory. Use for "
          "searching (rg/grep/find), git, building, and running tests."},
         {"parameters",
          {{"type", "object"},
           {"properties",
            {{"command", {{"type", "string"}, {"description", "Bash command to run"}}},
             {"timeout_sec",
              {{"type", "integer"},
               {"description",
                "Timeout in seconds (defaults to the configured shell_timeout_sec)"}}}}},
           {"required", json::array({"command"})}}}}}},
      {{"type", "function"},
       {"function",
        {{"name", "web_search"},
         {"description",
          "Search the web for current docs, versions, or external info."},
         {"parameters",
          {{"type", "object"},
           {"properties",
            {{"query", {{"type", "string"}, {"description", "Search query"}}}}},
           {"required", json::array({"query"})}}}}}},
  });

  json out = json::array();
  for (auto& t : all) {
    std::string name = t["function"]["name"].get<std::string>();
    if (cfg.tool_enabled(name)) out.push_back(std::move(t));
  }
  return out;
}

bool tool_needs_approval(const std::string& name) {
  return name == "run_shell" || name == "edit_file" || name == "write_file";
}

std::string simple_unified_diff(const std::string& old_text,
                                const std::string& new_text, int context) {
  auto a = split_lines(old_text);
  auto b = split_lines(new_text);

  size_t pref = 0;
  while (pref < a.size() && pref < b.size() && a[pref] == b[pref]) ++pref;

  size_t suff = 0;
  while (suff < a.size() - pref && suff < b.size() - pref &&
         a[a.size() - 1 - suff] == b[b.size() - 1 - suff]) {
    ++suff;
  }

  size_t a_end = a.size() - suff;
  size_t b_end = b.size() - suff;
  if (pref == a_end && pref == b_end) return "";

  size_t ctx_start = pref > static_cast<size_t>(context) ? pref - context : 0;
  size_t ctx_end_a = std::min(a.size(), a_end + static_cast<size_t>(context));

  std::ostringstream out;
  out << "@@ -" << (ctx_start + 1) << "," << (ctx_end_a - ctx_start) << " +"
      << (ctx_start + 1) << "," << (ctx_end_a - ctx_start + (b_end - a_end))
      << " @@\n";

  for (size_t i = ctx_start; i < pref; ++i) out << " " << a[i] << "\n";
  constexpr size_t kMaxHunkLines = 40;
  size_t shown = 0;
  for (size_t i = pref; i < a_end; ++i) {
    if (++shown <= kMaxHunkLines) out << "-" << a[i] << "\n";
  }
  if (shown > kMaxHunkLines)
    out << "-... (" << (shown - kMaxHunkLines) << " more removed lines)\n";
  shown = 0;
  for (size_t i = pref; i < b_end; ++i) {
    if (++shown <= kMaxHunkLines) out << "+" << b[i] << "\n";
  }
  if (shown > kMaxHunkLines)
    out << "+... (" << (shown - kMaxHunkLines) << " more added lines)\n";
  for (size_t i = a_end; i < ctx_end_a; ++i) out << " " << a[i] << "\n";

  std::string s = out.str();
  if (!s.empty() && s.back() == '\n') s.pop_back();
  return s;
}

ToolPreview preview_tool_call(const ToolCall& tc) {
  auto j = parse_args(tc.arguments);
  ToolPreview p;
  if (tc.name == "run_shell") {
    std::string cmd = j.value("command", "");
    p.title = "run_shell";
    p.summary = "$ " + cmd;
    p.diff = "$ " + cmd;
  } else if (tc.name == "edit_file") {
    std::string path = j.value("path", "");
    std::string old_s = j.value("old_str", "");
    std::string new_s = j.value("new_str", "");
    p.title = "edit_file: " + path;
    p.summary = "edit " + path;
    std::string cur, err;
    if (read_entire_file(path, cur, err)) {
      auto pos = cur.find(old_s);
      if (pos != std::string::npos) {
        std::string next = cur;
        next.replace(pos, old_s.size(), new_s);
        p.diff = simple_unified_diff(cur, next);
      } else {
        p.diff = "(target string not found in " + path + ")";
      }
    } else {
      p.diff = "(" + err + ")";
    }
  } else if (tc.name == "write_file") {
    std::string path = j.value("path", "");
    std::string content = j.value("content", "");
    p.title = "write_file: " + path;
    p.summary = "write " + path + " (" + std::to_string(count_lines(content)) + " lines)";
    std::string cur, err;
    if (read_entire_file(path, cur, err))
      p.diff = simple_unified_diff(cur, content);
    else
      p.diff = simple_unified_diff("", content);
  } else if (tc.name == "read_file") {
    std::string path = j.value("path", "");
    p.title = "read_file: " + path;
    p.summary = "read " + path;
  } else if (tc.name == "web_search") {
    std::string q = j.value("query", j.value("q", ""));
    p.title = "web_search";
    p.summary = "web_search: " + q;
  } else {
    p.title = tc.name;
    p.summary = tc.name;
  }
  return p;
}

ToolExecResult execute_tool(const ToolCall& tc, const Config& cfg,
                            const CancelToken& cancel) {
  auto j = parse_args(tc.arguments);
  ToolExecResult r;

  // The model can still hallucinate a call for a tool hidden from the schema.
  if (!cfg.tool_enabled(tc.name)) {
    r.ok = false;
    r.output = "error: tool '" + tc.name +
               "' is not available in this session (settings or "
               "--allow-tools/--deny-tools)";
    r.summary = "refused: " + tc.name + " is disabled";
    return r;
  }

  if (tc.name == "read_file") {
    std::string path = j.value("path", "");
    int start = std::max(1, j.value("start_line", 1));
    int end = j.value("end_line", 0);
    std::string content, err;
    if (!read_entire_file(path, content, err)) {
      r.ok = false;
      r.output = "error: " + err;
      r.summary = "read " + path + " (failed)";
      return r;
    }
    auto lines = split_lines(content);
    int total = static_cast<int>(lines.size());
    int last = (end > 0) ? std::min(end, total) : std::min(start + kMaxReadLines - 1, total);
    std::ostringstream out;
    size_t bytes = 0;
    int shown = 0;
    for (int i = start; i <= last; ++i) {
      std::string row = std::to_string(i) + ": " + lines[i - 1] + "\n";
      if (bytes + row.size() > kMaxReadBytes) {
        out << "... [byte limit reached at line " << i << " of " << total << "]\n";
        break;
      }
      out << row;
      bytes += row.size();
      ++shown;
    }
    if (last < total)
      out << "... [showing lines " << start << "-" << last << " of " << total << "]\n";
    r.output = out.str();
    r.summary = "read " + path + " (" + std::to_string(shown) + "/" +
                std::to_string(total) + " lines)";
    return r;
  }

  if (tc.name == "edit_file") {
    std::string path = j.value("path", "");
    std::string old_s = j.value("old_str", "");
    std::string new_s = j.value("new_str", "");
    std::string cur, err;
    if (!read_entire_file(path, cur, err)) {
      r.ok = false;
      r.output = "error: " + err;
      r.summary = "edit " + path + " (failed)";
      return r;
    }
    if (old_s.empty()) {
      r.ok = false;
      r.output = "error: old_str must not be empty";
      r.summary = "edit " + path + " (empty target)";
      return r;
    }
    auto pos = cur.find(old_s);
    if (pos == std::string::npos) {
      r.ok = false;
      r.output = "error: old_str not found in " + path;
      r.summary = "edit " + path + " (not found)";
      return r;
    }
    if (cur.find(old_s, pos + 1) != std::string::npos) {
      r.ok = false;
      r.output = "error: old_str matches multiple locations in " + path +
                 "; include more surrounding context";
      r.summary = "edit " + path + " (ambiguous)";
      return r;
    }
    std::string next = cur;
    next.replace(pos, old_s.size(), new_s);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
      r.ok = false;
      r.output = "error: cannot write " + path;
      r.summary = "edit " + path + " (write failed)";
      return r;
    }
    out << next;
    r.diff = simple_unified_diff(cur, next);
    int old_l = count_lines(old_s), new_l = count_lines(new_s);
    r.summary = "edit " + path + " (+" + std::to_string(new_l) + " -" +
                std::to_string(old_l) + ")";
    r.output = "edited " + path + "\n" + r.diff;
    return r;
  }

  if (tc.name == "write_file") {
    std::string path = j.value("path", "");
    std::string content = j.value("content", "");
    std::string cur, err;
    bool existed = read_entire_file(path, cur, err);
    try {
      fs::path p(path);
      if (p.has_parent_path()) fs::create_directories(p.parent_path());
    } catch (const std::exception& e) {
      r.ok = false;
      r.output = std::string("error creating directories: ") + e.what();
      r.summary = "write " + path + " (failed)";
      return r;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
      r.ok = false;
      r.output = "error: cannot write " + path;
      r.summary = "write " + path + " (failed)";
      return r;
    }
    out << content;
    r.diff = simple_unified_diff(existed ? cur : "", content);
    int lines = count_lines(content);
    r.summary = "write " + path + " (" + std::to_string(lines) + " lines)";
    r.output = "wrote " + path + " (" + std::to_string(content.size()) + " bytes, " +
               std::to_string(lines) + " lines)";
    return r;
  }

  if (tc.name == "run_shell") {
    std::string cmd = j.value("command", "");
    int timeout = std::clamp(j.value("timeout_sec", cfg.shell_timeout_sec), 1, 600);
    auto sr = run_bash(cmd, timeout, cancel);
    std::string body = truncate_middle(sr.output, kMaxShellBytes);
    std::ostringstream out;
    if (sr.canceled)
      out << "[canceled]\n";
    else if (sr.timed_out)
      out << "[timed out after " << timeout << "s]\n";
    out << "exit_code: " << sr.exit_code << "\n";
    if (!body.empty()) out << body;
    r.ok = !sr.canceled && !sr.timed_out && sr.exit_code == 0;
    r.output = out.str();
    int lines = count_lines(sr.output);
    std::string short_cmd = cmd.size() > 60 ? cmd.substr(0, 57) + "..." : cmd;
    r.summary = "$ " + short_cmd + " → exit " + std::to_string(sr.exit_code) + " (" +
                std::to_string(lines) + " lines)";
    return r;
  }

  if (tc.name == "web_search") {
    std::string query = j.value("query", j.value("q", ""));
    std::string backend;
    auto results = web_search(query, cfg, cancel, &backend);
    r.output = format_results(query, results, backend);
    r.summary = "web_search \"" + query + "\" → " + std::to_string(results.size()) +
                " results (" + backend + ")";
    return r;
  }

  r.ok = false;
  r.output = "error: unknown tool '" + tc.name + "'";
  r.summary = "unknown tool: " + tc.name;
  return r;
}

std::string run_quick_cmd(const std::string& cmd, int max_bytes) {
  FILE* fp = popen(cmd.c_str(), "r");
  if (!fp) return "";
  std::string out;
  char buf[1024];
  while (size_t n = fread(buf, 1, sizeof(buf), fp)) {
    out.append(buf, n);
    if (static_cast<int>(out.size()) >= max_bytes) break;
  }
  pclose(fp);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  return out;
}

std::string build_runtime_context(bool auto_approve, const std::string& model) {
  using namespace std::chrono;
  std::time_t tt = system_clock::to_time_t(system_clock::now());
  std::tm local{};
  localtime_r(&tt, &local);

  // Date-only (no HH:MM) so the system prompt stays byte-identical across
  // turns and preserves LLM KV prefix caching on vLLM / ollama.
  std::ostringstream ctx;
  ctx << "\n\nRuntime:\n- date: " << std::put_time(&local, "%Y-%m-%d %z");

  std::ostringstream zbuf;
  zbuf << std::put_time(&local, "%Z");
  if (!zbuf.str().empty()) ctx << " (" << zbuf.str() << ")";

  if (const char* tz = std::getenv("TZ"); tz && *tz) ctx << " [TZ=" << tz << "]";
  ctx << "\n- approval mode: "
      << (auto_approve
              ? "auto-approve ON — mutating tools run without asking"
              : "mutating tools (edit_file, write_file, run_shell) ask the user "
                "for approval first; a denied call is reported back as denied")
      << "\n- model: " << model;
  return ctx.str();
}

std::string build_workspace_context() {
  std::ostringstream ctx;
  std::error_code ec;
  fs::path cwd = fs::current_path(ec);
  ctx << "\n\nWorkspace:\n- cwd: " << cwd.string();

  std::string branch = run_quick_cmd("git rev-parse --abbrev-ref HEAD 2>/dev/null", 256);
  std::string root = run_quick_cmd("git rev-parse --show-toplevel 2>/dev/null", 512);
  if (!branch.empty()) {
    ctx << "\n- git branch: " << branch;
    std::string st = run_quick_cmd("git status --short 2>/dev/null | head -n 30", 2048);
    if (!st.empty()) ctx << "\n- git status:\n" << st;
  }

  // Auto-load AGENTS.md from cwd or git root (prefer cwd).
  std::vector<fs::path> candidates = {cwd / "AGENTS.md"};
  if (!root.empty() && fs::path(root) != cwd)
    candidates.push_back(fs::path(root) / "AGENTS.md");
  for (auto& p : candidates) {
    std::string body, err;
    if (read_entire_file(p.string(), body, err) && !body.empty()) {
      if (body.size() > 8192) body = body.substr(0, 8192) + "\n...[truncated]";
      ctx << "\n\nProject instructions (" << p.filename().string() << "):\n" << body;
      break;
    }
  }
  return ctx.str();
}

std::string expand_file_mentions(const std::string& prompt,
                                 std::vector<std::string>* attached) {
  std::ostringstream extra;
  std::istringstream iss(prompt);
  std::string tok;
  std::vector<std::string> seen;
  while (iss >> tok) {
    if (tok.size() < 2 || tok[0] != '@') continue;
    std::string path = tok.substr(1);
    // Strip trailing punctuation like comma/period/paren.
    while (!path.empty() && std::string(".,;:)]}").find(path.back()) != std::string::npos)
      path.pop_back();
    if (path.empty() || std::find(seen.begin(), seen.end(), path) != seen.end()) continue;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) continue;
    std::string content, err;
    if (!read_entire_file(path, content, err)) continue;
    seen.push_back(path);
    if (attached) attached->push_back(path);
    if (content.size() > 16384)
      content = content.substr(0, 16384) + "\n... [truncated]";
    extra << "\n\n<file path=\"" << path << "\">\n" << content << "\n</file>";
  }
  return prompt + extra.str();
}

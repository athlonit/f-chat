#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include <nlohmann/json.hpp>

#include "api.hpp"
#include "config.hpp"
#include "session.hpp"
#include "tools.hpp"
#include "ui.hpp"

namespace {

using nlohmann::json;

CancelToken* g_cancel = nullptr;

void on_sigint(int) {
  if (g_cancel) g_cancel->flag = true;
}

void usage() {
  // Table-driven so the columns can never drift out of alignment.
  struct Row {
    std::string flag;
    std::string desc;
  };
  const std::string cfg_desc = "config file to load and save (default " +
                               Config::config_path() + ")";
  const struct {
    const char* title;
    std::vector<Row> rows;
  } groups[] = {
      {"Connection (override config/env)",
       {{"--url URL", "OpenAI-compatible base URL"},
        {"--model NAME", "model id (default: auto)"},
        {"--key KEY", "bearer token if the endpoint needs one"},
        {"--tavily KEY", "Tavily API key for web_search"}}},
      {"Session",
       {{"--config PATH", cfg_desc},
        {"--cwd DIR", "run in DIR (workspace context, tools, sessions)"},
        {"--system-prompt TEXT", "replace the system prompt"},
        {"--append-system-prompt TEXT", "extra instructions appended to it"}}},
      {"Modes",
       {{"-p, --prompt TEXT", "one-shot headless mode (use '-' to read stdin)"},
        {"-c, --continue", "resume latest session for the current directory"},
        {"-r, --resume ID", "resume session ID (fails if missing)"},
        {"-s, --session ID", "named session: continues it if it exists"},
        {"--list-sessions", "list sessions and exit (--all for every cwd)"},
        {"--list-models", "list models of the endpoint and exit"},
        {"--yolo", "auto-approve mutating tool calls"},
        {"--max-rounds N", "max tool iterations per turn (default: 40)"},
        {"--timeout SEC", "wall-clock budget for the run (0 = none)"},
        {"-h, --help", "this help"}}},
      {"Tool scoping",
       {{"--no-tools", "disable all tools"},
        {"--allow-tools LIST", "only these tools (comma separated; wins)"},
        {"--deny-tools LIST", "hide these tools"}}},
      {"Scripting & generation",
       {{"--json", "machine-readable JSON result envelope"},
        {"-q, --quiet", "suppress [tool]/[attached] progress on stderr"},
        {"--usage", "token-usage line on stderr"},
        {"--print-session-id", "print [session] ID on stderr"},
        {"--explain-denials", "tell the model why a call was denied"},
        {"--exit-on-denial", "stop the run (exit 3) when a call is denied"},
        {"--stdin-as-file", "wrap piped stdin in a <file path=\"(stdin)\"> block"},
        {"--max-tokens N", "generation cap"},
        {"--temperature F", "sampling temperature"},
        {"--thinking-level LEVEL", "reasoning effort (auto|none|minimal|low|medium|high|xhigh|max)"}}},
  };

  size_t w = 0;
  for (auto& g : groups)
    for (auto& r : g.rows) w = std::max(w, strlen(r.flag.c_str()));

  std::printf("f-chat — minimal agentic coding TUI\nusage: f-chat [options] [-p PROMPT]\n");
  for (auto& g : groups) {
    std::printf("\n%s:\n", g.title);
    for (auto& r : g.rows)
      std::printf("  %-*s  %s\n", static_cast<int>(w), r.flag.c_str(), r.desc.c_str());
  }
  std::printf(
      "\nenv: FCHAT_URL, FCHAT_MODEL, FCHAT_API_KEY, TAVILY_API_KEY\n"
      "exit codes: 0 ok · 1 API error · 2 bad session · 3 denied · 4 max-rounds\n"
      "            124 timeout · 130 canceled\n");
}

struct Opts {
  std::string prompt, session, resume, append_prompt;
  bool cont = false, list_sessions = false, all = false, list_models = false;
  bool json_out = false, quiet = false, usage_line = false, print_sid = false;
  bool explain_denials = false, exit_on_denial = false, stdin_as_file = false;
  bool has_prompt = false;
  int timeout_sec = 0;
};

bool ask_tty_approval(const ToolPreview& prev, bool& session_allow) {
  std::fprintf(stderr, "\n[approve] %s\n", prev.title.c_str());
  if (!prev.diff.empty()) std::fprintf(stderr, "%s\n", prev.diff.c_str());
  std::ifstream tty("/dev/tty");
  if (!tty) {
    std::fprintf(stderr, "non-interactive: denied (pass --yolo to auto-approve)\n");
    return false;
  }
  std::fprintf(stderr, "Allow? [y]es / [a]ll / [N]o: ");
  std::fflush(stderr);
  std::string ans;
  if (!std::getline(tty, ans)) return false;
  if (!ans.empty() && (ans[0] == 'a' || ans[0] == 'A')) {
    session_allow = true;
    return true;
  }
  return !ans.empty() && (ans[0] == 'y' || ans[0] == 'Y');
}

int run_headless(const Config& cfg, const Opts& o, const std::string& load_id) {
  std::string prompt = o.prompt;
  std::string piped;
  if (prompt == "-") {
    std::ostringstream ss;
    ss << std::cin.rdbuf();
    prompt = ss.str();
  } else if (!isatty(STDIN_FILENO)) {
    std::ostringstream ss;
    ss << std::cin.rdbuf();
    piped = ss.str();
    if (!piped.empty()) prompt = prompt + "\n\n" + piped;
  }
  if (prompt.empty()) {
    std::fprintf(stderr, "f-chat: empty prompt\n");
    return 1;
  }
  if (!piped.empty() && o.stdin_as_file)
    prompt += "\n\n<file path=\"(stdin)\">\n" + piped + "\n</file>";

  ApiClient api(cfg.endpoint, cfg.api_key, cfg.model, cfg.max_tokens, cfg.temperature);
  api.set_thinking(cfg.thinking_level);
  std::vector<ChatMessage> history;
  std::string sid = o.session.empty() ? load_id : o.session;
  if (!sid.empty() && !load_session(sid, history)) {
    if (!o.resume.empty() && o.resume == sid) {
      std::fprintf(stderr, "f-chat: no session '%s'\n", sid.c_str());
      return 2;
    }
    // -s / -c with no prior chat: start fresh, save under that id.
    history.clear();
  }

  auto note = [&](const std::string& msg) {
    if (o.quiet) return;
    std::fputs(msg.c_str(), stderr);
    std::fflush(stderr);
  };

  std::vector<std::string> attached;
  std::string expanded = expand_file_mentions(prompt, &attached);
  for (auto& f : attached) note("[attached] " + f + "\n");
  history.push_back({"user", expanded, "", {}});

  std::string workspace_ctx = build_workspace_context();
  auto tools = all_tools_schema(cfg);
  CancelToken cancel;
  g_cancel = &cancel;
  std::signal(SIGINT, on_sigint);

  // Wall-clock budget trips the same token SIGINT uses.
  std::atomic<bool> timed_out{false};
  std::atomic<bool> done{false};
  std::thread watchdog;
  if (o.timeout_sec > 0)
    watchdog = std::thread([&] {
      for (int i = 0; i < o.timeout_sec * 10 && !done.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (!done.load()) {
        timed_out = true;
        cancel.flag = true;
      }
    });

  bool session_allow = cfg.yolo;
  int exit_code = 0;
  std::string stop = "end_turn";
  int rounds = 0;
  size_t n_tools = 0;
  bool turn_complete = false;  // model stopped requesting tools
  json denials = json::array();
  TokenUsage totals;
  int context_tokens = 0;
  std::string last_content, last_finish;
  auto t0 = std::chrono::steady_clock::now();

  for (int iter = 0; iter < cfg.max_tool_rounds; ++iter) {
    std::vector<ChatMessage> req = history;
    if (!cfg.system_prompt.empty()) {
      // Rebuilt each round so the timestamp is current and the model learns
      // when "a"llow at the prompt switches it to auto-approve.
      std::string p = cfg.system_prompt + workspace_ctx +
                      build_runtime_context(session_allow, api.model());
      if (cancel.flag) p += "\n NOTE: the run is being cancelled; wrap up now.";
      req.insert(req.begin(), {"system", p, "", {}});
    }

    StreamCallbacks cb;
    if (!o.json_out)
      cb.on_content = [](const std::string& s) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        std::fflush(stdout);
      };

    TurnResult tr = api.stream_chat(req, tools, cb, cancel);
    rounds = iter + 1;
    totals.prompt += tr.usage.prompt;
    totals.completion += tr.usage.completion;
    totals.total += tr.usage.total;
    if (tr.usage.prompt > 0) context_tokens = tr.usage.prompt;
    if (!o.json_out && !tr.content.empty()) std::fputc('\n', stdout);
    if (!tr.content.empty()) last_content = tr.content;
    if (!tr.finish_reason.empty()) last_finish = tr.finish_reason;
    if (tr.canceled) {
      stop = timed_out.load() ? "timeout" : "canceled";
      note("\n[" + stop + "]\n");
      exit_code = timed_out.load() ? 124 : 130;
      break;
    }
    if (!tr.error.empty()) {
      stop = "error";
      if (!o.json_out) std::fprintf(stderr, "error: %s\n", tr.error.c_str());
      exit_code = 1;
      break;
    }
    if (!tr.content.empty() || !tr.tool_calls.empty())
      history.push_back({"assistant", tr.content, "", tr.tool_calls});
    if (tr.tool_calls.empty()) {
      turn_complete = true;
      break;
    }

    for (auto& tc : tr.tool_calls) {
      ++n_tools;
      auto prev = preview_tool_call(tc);
      if (tool_needs_approval(tc.name) && !session_allow) {
        if (!ask_tty_approval(prev, session_allow)) {
          std::string why = "tool call denied by user";
          if (o.explain_denials)
            why = "denied by the caller: '" + tc.name +
                  "' needs approval. Ask the caller to pass --yolo, or work with "
                  "the read-only tools instead";
          denials.push_back({{"name", tc.name}, {"args", tc.arguments}});
          note("[denied] " + prev.summary + "\n");
          history.push_back({"tool", "error: " + why, tc.id, {}});
          if (o.exit_on_denial) {
            stop = "denied";
            exit_code = 3;
            break;
          }
          continue;
        }
      }
      auto res = execute_tool(tc, cfg, cancel);
      note("[tool] " + res.summary + "\n");
      history.push_back({"tool", res.output, tc.id, {}});
      if (cancel.canceled()) break;
    }
    if (stop == "denied") break;
    if (cancel.canceled()) {
      stop = timed_out.load() ? "timeout" : "canceled";
      note("\n[" + stop + "]\n");
      exit_code = timed_out.load() ? 124 : 130;
      break;
    }
  }

  // Loop exhausted without the model finishing: report it instead of
  // exiting 0 with a dangling tool round.
  if (turn_complete && last_finish == "length") {
    // Generation was cut off by max_tokens: not an error, but the caller
    // should know the answer is truncated.
    stop = "length";
  }
  if (!turn_complete && stop == "end_turn") {
    stop = "max_rounds";
    exit_code = 4;
    note("[max-rounds] stopped after " + std::to_string(rounds) + " rounds\n");
  }

  done = true;
  if (watchdog.joinable()) watchdog.join();

  std::error_code ec;
  sid = save_session(sid, std::filesystem::current_path(ec).string(), api.model(), history);
  g_cancel = nullptr;

  long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();

  if (o.json_out) {
    json out{{"ok", exit_code == 0},
             {"exit_code", exit_code},
             {"stop_reason", stop},
             {"finish_reason", last_finish},
             {"session", sid},
             {"model", api.model()},
             {"endpoint", api.base_url()},
             {"thinking_level", api.thinking().empty() ? "auto" : api.thinking()},
             {"rounds", rounds},
             {"tool_calls", n_tools},
             {"denials", denials},
             {"duration_ms", ms},
             {"usage", {{"prompt", totals.prompt},
                        {"completion", totals.completion},
                        {"total", totals.total},
                        {"context_tokens", context_tokens}}},
             {"content", last_content}};
    // replace: last_content may carry invalid UTF-8; the contract promises
    // one envelope on stdout even then.
    std::printf("%s\n", out.dump(2, ' ', false, json::error_handler_t::replace).c_str());
  } else {
    if (o.usage_line)
      std::fprintf(stderr,
                   "[usage] prompt=%d completion=%d total=%d context=%d rounds=%d "
                   "tools=%zu %ldms\n",
                   totals.prompt, totals.completion, totals.total, context_tokens, rounds,
                   n_tools, ms);
    if (o.print_sid) std::fprintf(stderr, "[session] %s\n", sid.c_str());
  }
  return exit_code;
}

}  // namespace

int main(int argc, char** argv) {
  std::string config_path, cwd_arg;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if ((a == "--config" || a == "--cwd") && i + 1 < argc) {
      (a == "--config" ? config_path : cwd_arg) = argv[++i];
    } else if (a == "--config" || a == "--cwd") {
      std::fprintf(stderr, "f-chat: %s requires a value\n", a.c_str());
      return 1;
    }
  }

  Config cfg = Config::load(config_path);
  Opts o;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&](const char* what) -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "f-chat: %s requires a value\n", what);
        std::exit(1);
      }
      return argv[++i];
    };
    if (a == "--config" || a == "--cwd") {
      ++i;  // handled in the pre-pass (config must load before the rest)
    } else if (a == "--url") {
      cfg.endpoint = next("--url");
    } else if (a == "--model") {
      cfg.model = next("--model");
    } else if (a == "--key") {
      cfg.api_key = next("--key");
    } else if (a == "--tavily") {
      cfg.tavily_api_key = next("--tavily");
    } else if (a == "-p" || a == "--prompt") {
      o.has_prompt = true;
      o.prompt = next("--prompt");
    } else if (a == "-c" || a == "--continue") {
      o.cont = true;
    } else if (a == "-r" || a == "--resume") {
      o.resume = next("--resume");
    } else if (a == "-s" || a == "--session") {
      o.session = next("--session");
    } else if (a == "--list-sessions") {
      o.list_sessions = true;
    } else if (a == "--all") {
      o.all = true;
    } else if (a == "--yolo") {
      cfg.yolo = true;
    } else if (a == "--max-rounds") {
      cfg.max_tool_rounds = std::max(1, std::atoi(next("--max-rounds").c_str()));
    } else if (a == "--timeout") {
      o.timeout_sec = std::max(0, std::atoi(next("--timeout").c_str()));
    } else if (a == "--no-tools") {
      cfg.tools_enabled = false;
    } else if (a == "--allow-tools") {
      cfg.allow_tools = next("--allow-tools");
    } else if (a == "--deny-tools") {
      cfg.deny_tools = next("--deny-tools");
    } else if (a == "--system-prompt") {
      cfg.system_prompt = next("--system-prompt");
    } else if (a == "--append-system-prompt") {
      o.append_prompt = next("--append-system-prompt");
    } else if (a == "--max-tokens") {
      cfg.max_tokens = std::max(0, std::atoi(next("--max-tokens").c_str()));
    } else if (a == "--temperature") {
      cfg.temperature = std::atof(next("--temperature").c_str());
    } else if (a == "--thinking-level") {
      auto v = next("--thinking-level");
      cfg.thinking_level = (v.empty() || v == "auto") ? "auto" : v;
    } else if (a == "--json") {
      o.json_out = true;
    } else if (a == "-q" || a == "--quiet") {
      o.quiet = true;
    } else if (a == "--usage") {
      o.usage_line = true;
    } else if (a == "--print-session-id") {
      o.print_sid = true;
    } else if (a == "--explain-denials") {
      o.explain_denials = true;
    } else if (a == "--exit-on-denial") {
      o.exit_on_denial = true;
    } else if (a == "--stdin-as-file") {
      o.stdin_as_file = true;
    } else if (a == "--list-models") {
      o.list_models = true;
    } else if (a == "-h" || a == "--help") {
      usage();
      return 0;
    } else {
      std::fprintf(stderr, "f-chat: unknown option %s\n", a.c_str());
      usage();
      return 1;
    }
  }

  if (!o.append_prompt.empty()) cfg.system_prompt += "\n" + o.append_prompt;

  if (!cwd_arg.empty()) {
    std::error_code ec;
    std::filesystem::current_path(cwd_arg, ec);
    if (ec) {
      std::fprintf(stderr, "f-chat: cannot cd to %s: %s\n", cwd_arg.c_str(),
                   ec.message().c_str());
      return 1;
    }
  }

  std::error_code ec;
  std::string cwd = std::filesystem::current_path(ec).string();

  if (o.list_sessions) {
    auto list = list_sessions(o.all ? "" : cwd);
    if (o.json_out) {
      json arr = json::array();
      for (auto& s : list)
        arr.push_back({{"id", s.id},
                       {"cwd", s.cwd},
                       {"model", s.model},
                       {"updated", s.updated},
                       {"preview", s.preview}});
      std::printf("%s\n", arr.dump(2).c_str());
    } else if (list.empty()) {
      std::fprintf(stderr, "no sessions for %s\n", cwd.c_str());
      return 1;
    } else {
      for (auto& s : list)
        std::printf("%s\t%s\t%-18s\t%s\n", s.id.c_str(), s.updated.c_str(),
                    s.model.c_str(), s.preview.c_str());
    }
    return 0;
  }

  if (o.list_models) {
    ApiClient api(cfg.endpoint, cfg.api_key, cfg.model);
    std::string err;
    auto models = api.list_models(&err);
    if (models.empty()) {
      std::fprintf(stderr, "no models: %s\n", err.c_str());
      return 1;
    }
    for (auto& m : models) std::printf("%s\n", m.c_str());
    return 0;
  }

  std::string resume_id = o.resume;
  if (resume_id.empty() && o.cont) resume_id = latest_session_for_cwd(cwd);
  // A named session resumes if it exists; otherwise the fresh chat is saved
  // under that name (see ChatApp::save_session).
  if (!o.session.empty()) resume_id = o.session;

  if (o.has_prompt) return run_headless(cfg, o, resume_id);
  return run_ui(std::move(cfg), std::move(resume_id));
}

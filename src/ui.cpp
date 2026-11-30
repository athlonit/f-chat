#include "ui.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>

#include "api.hpp"
#include "http.hpp"
#include "md.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "tools.hpp"

using namespace ftxui;

namespace {

std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}

std::string format_tokens(int n) {
  if (n <= 0) return "";
  if (n < 1000) return std::to_string(n) + " tok";
  std::ostringstream os;
  os << std::fixed << std::setprecision(1) << (n / 1000.0) << "k tok";
  return os.str();
}

std::string base64_encode(const std::string& in) {
  static const char* kTab =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((in.size() + 2) / 3) * 4);
  int val = 0, valb = -6;
  for (unsigned char c : in) {
    val = (val << 8) + c;
    valb += 8;
    while (valb >= 0) {
      out.push_back(kTab[(val >> valb) & 0x3F]);
      valb -= 6;
    }
  }
  if (valb > -6) out.push_back(kTab[((val << 8) >> (valb + 8)) & 0x3F]);
  while (out.size() % 4) out.push_back('=');
  return out;
}

void copy_osc52(const std::string& s) {
  std::string b64 = base64_encode(s);
  if (std::getenv("TMUX"))
    std::printf("\033Ptmux;\033\033]52;c;%s\a\033\\", b64.c_str());
  else
    std::printf("\033]52;c;%s\a", b64.c_str());
  std::fflush(stdout);
}

Element render_diff(const std::string& diff, int max_lines = 40) {
  Elements lines;
  std::istringstream iss(diff);
  std::string line;
  int count = 0;
  while (std::getline(iss, line)) {
    if (++count > max_lines) {
      lines.push_back(text("  ... (diff truncated)") | dim);
      break;
    }
    if (!line.empty() && line[0] == '+')
      lines.push_back(text("  " + line) | color(0x98c379_rgb));
    else if (!line.empty() && line[0] == '-')
      lines.push_back(text("  " + line) | color(0xe06c75_rgb));
    else if (line.rfind("@@", 0) == 0)
      lines.push_back(text("  " + line) | color(0x56b6c2_rgb));
    else if (line.rfind("$ ", 0) == 0)
      lines.push_back(text("  " + line) | color(0xe5c07b_rgb) | bold);
    else
      lines.push_back(text("  " + line) | dim);
  }
  return vbox(std::move(lines));
}

}  // namespace

class ChatApp : public ComponentBase {
 public:
  ChatApp(Config cfg, std::string resume_id)
      : cfg_(std::move(cfg)),
        session_auto_approve_(cfg_.yolo),
        session_id_(std::move(resume_id)),
        api_(std::make_unique<ApiClient>(cfg_.endpoint, cfg_.api_key, cfg_.model,
                                        cfg_.max_tokens, cfg_.temperature)),
        workspace_ctx_(build_workspace_context()) {
    api_->set_thinking(cfg_.thinking_level);
  }

  int run(Component self) {
    std::string err;
    models_ = api_->list_models(&err);

    if (!session_id_.empty()) load_into_ui(session_id_);

    input_ = Input(&input_text_, " ask anything — @file, Ctrl+E editor, /help ");
    Add(input_);
    screen_.Loop(self);

    cancel_->flag = true;
    resolve_approval(2);
    ticker_on_ = false;
    if (worker_.joinable()) worker_.join();
    if (ticker_.joinable()) ticker_.join();
    return 0;
  }

 private:
  struct Entry {
    enum Kind { User, Assistant, Reasoning, Tool, Diff, Status, Error } kind;
    std::string text;
  };

  struct PendingApproval {
    ToolPreview preview;
    bool active = false;
    bool modal_opened = false;
    bool decided = false;
    int decision = 2;  // 0=allow, 1=allow_all, 2=deny
  };

  // ---- state ----
  Config cfg_;
  // Toggled by /yolo and "Allow all" on the UI thread, read by worker_ for the
  // system prompt and the approval gate.
  std::atomic<bool> session_auto_approve_{false};
  std::string session_id_;
  std::unique_ptr<ApiClient> api_;
  std::vector<std::string> models_;
  std::string workspace_ctx_;

  // Thinking-level probe cache, refreshed when the palette is opened. Kept
  // per endpoint+model so switching servers or models re-probes exactly once.
  std::string thinking_probe_key_;
  std::vector<std::string> thinking_levels_;
  bool thinking_supported_ = true;

  std::mutex mu_;
  std::vector<Entry> entries_;
  std::vector<ChatMessage> history_;
  std::string live_content_, live_reasoning_;
  int last_prompt_tokens_ = 0;
  bool busy_ = false;

  // UI-thread render cache (avoids O(N) markdown parsing & layout every frame).
  struct CachedEntry {
    Entry::Kind kind = Entry::Status;
    std::string text;
    Element elem;
  };
  std::vector<CachedEntry> render_cache_;
  bool cache_show_reasoning_ = true;
  std::string cached_lc_, cached_lr_;
  Element cached_lc_elem_, cached_lr_elem_;

  std::string input_text_;
  std::vector<std::string> input_history_;
  int hist_idx_ = -1;
  bool follow_ = true;
  int focus_idx_ = 0;
  std::atomic<int> tick_{0};

  // Tool approval synchronization between worker_ and UI thread.
  std::mutex approval_mu_;
  std::condition_variable approval_cv_;
  PendingApproval approval_;

  // Popup dialog state (see open_picker / open_editor / open_help / open_approval).
  bool modal_shown_ = false;
  bool modal_is_approval_ = false;
  bool modal_is_settings_ = false;
  Component modal_;
  std::vector<std::string> modal_items_;
  int modal_sel_ = 0;

  // Ctrl+P settings palette.
  std::shared_ptr<SettingsPanel> settings_;
  bool cfg_dirty_ = false;

  std::shared_ptr<CancelToken> cancel_ = std::make_shared<CancelToken>();
  ScreenInteractive screen_ = ScreenInteractive::Fullscreen();
  Component input_;
  std::thread worker_, ticker_;
  std::atomic<bool> ticker_on_{false};
  std::chrono::steady_clock::time_point last_post_{};

  // ---- rendering ----
  Element render_entry(const Entry& e) {
    switch (e.kind) {
      case Entry::User:
        return hbox({text("❯ ") | bold | color(0x61afef_rgb),
                     paragraph(e.text) | flex});
      case Entry::Assistant:
        return hbox({text("● ") | color(0x98c379_rgb),
                     render_markdown(e.text) | flex});
      case Entry::Reasoning:
        if (!cfg_.show_reasoning) return text("");
        return hbox({text("  ↳ ") | color(0x7f848e_rgb),
                     dim(render_markdown(e.text)) | flex});
      case Entry::Tool:
        return hbox({text("⚡ ") | color(0xe5c07b_rgb),
                     text(e.text) | color(0xe5c07b_rgb)});
      case Entry::Diff:
        return render_diff(e.text, 24);
      case Entry::Error:
        return hbox({text("✗ ") | color(0xe06c75_rgb),
                     paragraph(e.text) | color(0xe06c75_rgb) | flex});
      case Entry::Status:
        return hbox({text("· ") | color(0x56b6c2_rgb), text(e.text) | dim});
    }
    return text("");
  }

  void sync_approval_modal() {
    ToolPreview prev;
    bool open_now = false;
    {
      std::lock_guard<std::mutex> lk(approval_mu_);
      if (approval_.active && !approval_.modal_opened && !modal_shown_) {
        prev = approval_.preview;
        approval_.modal_opened = true;
        open_now = true;
      }
    }
    if (open_now) open_approval(prev);
  }

  Element Render() override {
    sync_approval_modal();

    // Windowed snapshot: only copy entries near the viewport so Render() stays
    // O(1) regardless of transcript length.
    constexpr int kWinBefore = 24;
    constexpr int kWinAfter = 16;

    int total_entries = 0;
    bool busy = false;
    int tok = 0;
    bool has_lr = false, has_lc = false;
    int win_start = 0, win_end = 0;
    std::vector<Entry> window;
    std::string lc, lr;
    bool lc_changed = false, lr_changed = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      total_entries = static_cast<int>(entries_.size());
      busy = busy_;
      tok = last_prompt_tokens_;
      has_lr = busy && cfg_.show_reasoning && !live_reasoning_.empty();
      has_lc = busy && !live_content_.empty();

      int total_slots = total_entries + (has_lr ? 1 : 0) + (has_lc ? 1 : 0) + 1;
      if (follow_) focus_idx_ = total_slots - 1;
      focus_idx_ = std::clamp(focus_idx_, 0, total_slots - 1);

      win_start = std::max(0, std::min(focus_idx_, total_entries) - kWinBefore);
      win_end = std::min(total_entries, std::min(focus_idx_, total_entries) + kWinAfter);
      window.assign(entries_.begin() + win_start, entries_.begin() + win_end);

      if (has_lr && live_reasoning_ != cached_lr_) {
        lr = live_reasoning_;
        lr_changed = true;
      }
      if (has_lc && live_content_ != cached_lc_) {
        lc = live_content_;
        lc_changed = true;
      }
    }

    if (cache_show_reasoning_ != cfg_.show_reasoning) {
      render_cache_.clear();
      cache_show_reasoning_ = cfg_.show_reasoning;
    }
    if (static_cast<int>(render_cache_.size()) != total_entries)
      render_cache_.resize(total_entries);

    Elements elems;
    int offset = 0;
    if (win_start > 0) {
      elems.push_back(text("  ↑ " + std::to_string(win_start) +
                           " earlier entries (PgUp / Home)") |
                      dim);
      offset = 1;
    }
    for (int i = win_start; i < win_end; ++i) {
      const Entry& e = window[i - win_start];
      CachedEntry& ce = render_cache_[i];
      if (!ce.elem || ce.kind != e.kind || ce.text != e.text) {
        ce.kind = e.kind;
        ce.text = e.text;
        ce.elem = render_entry(e);
      }
      elems.push_back(ce.elem);
    }

    bool include_live = (win_end == total_entries);
    if (include_live) {
      if (has_lr) {
        if (lr_changed || !cached_lr_elem_) {
          cached_lr_ = std::move(lr);
          cached_lr_elem_ = render_entry({Entry::Reasoning, cached_lr_});
        }
        elems.push_back(cached_lr_elem_);
      } else {
        cached_lr_.clear();
        cached_lr_elem_ = nullptr;
      }
      if (has_lc) {
        if (lc_changed || !cached_lc_elem_) {
          cached_lc_ = std::move(lc);
          cached_lc_elem_ = render_entry({Entry::Assistant, cached_lc_});
        }
        elems.push_back(cached_lc_elem_);
      } else {
        cached_lc_.clear();
        cached_lc_elem_ = nullptr;
      }
      elems.push_back(text(""));
    } else if (win_end < total_entries) {
      elems.push_back(text("  ↓ " + std::to_string(total_entries - win_end) +
                           " newer entries (PgDn / End)") |
                      dim);
    }

    if (elems.empty()) elems.push_back(text(""));
    int local_focus = std::clamp(focus_idx_ - win_start + offset, 0,
                                 static_cast<int>(elems.size()) - 1);
    elems[local_focus] = focus(elems[local_focus]);
    auto transcript = vbox(elems) | yframe | flex;

    std::string status;
    if (busy) {
      static const char* sp[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
      status = std::string(sp[tick_++ % 10]) + " working · esc to stop";
    } else {
      status = "ready";
    }

    Elements hdr = {
        text(" f-chat ") | bold | color(0xf7f7f7_rgb) | bgcolor(0x3d6fb0_rgb),
        text(" " + api_->model() + " ") | dim,
        text("@" + parse_url(api_->base_url()).host) | dim,
    };
    if (tok > 0) hdr.push_back(text(" · " + format_tokens(tok)) | dim);
    if (session_auto_approve_)
      hdr.push_back(text(" [YOLO]") | bold | color(0xe5c07b_rgb));
    hdr.push_back(filler());
    hdr.push_back(text(status + " ") | (busy ? color(0xe5c07b_rgb) : dim));

    auto header = hbox(std::move(hdr)) | bgcolor(0x2c313a_rgb);

    auto input_line = hbox({text("❯ ") | bold | color(0x61afef_rgb),
                            input_->Render() | flex});
    std::string hints_text =
        "Enter send · Esc stop · ↑/↓ history · " +
        Keybinds::label(cfg_.keys.editor) + " $EDITOR · " +
        Keybinds::label(cfg_.keys.reasoning) + " reasoning · " +
        Keybinds::label(cfg_.keys.model) + " model · " +
        Keybinds::label(cfg_.keys.menu) + " settings · Ctrl+C quit";
    if (cfg_dirty_) hints_text += " · ● unsaved settings";
    auto hints = text(hints_text) | dim;

    auto main =
        vbox({header, separator(), transcript, separator(), input_line, hints});
    if (modal_shown_ && modal_)
      return dbox({std::move(main), modal_->Render() | clear_under | center});
    return main;
  }

  // ---- events ----
  bool OnEvent(Event e) override {
    sync_approval_modal();

    // Some terminals (this terminfo) send \x1bOH / \x1bOF for Home/End while
    // FTXUI only recognizes \x1b[H / \x1b[F. Normalize once, at the top.
    if (e.input() == "\x1bOH") e = Event::Home;
    if (e.input() == "\x1bOF") e = Event::End;

    if (modal_shown_ && modal_) {
      if (e == Event::Escape) {
        // The settings panel uses Esc for "back / clear filter" first.
        if (modal_is_settings_ && settings_ && settings_->handles_escape()) {
          settings_->OnEvent(e);
          return true;
        }
        if (modal_is_approval_) resolve_approval(2);
        close_popup();
        return true;
      }
      return modal_->OnEvent(e);
    }
    if (e == Event::Character('\r') || e == Event::Character('\n')) {
      submit();
      return true;
    }
    if (e == Event::Character('\x03')) {  // Ctrl+C
      if (busy_) {
        cancel_->flag = true;
        resolve_approval(2);
      } else {
        screen_.Exit();
      }
      return true;
    }
    if (e == Event::Escape) {
      if (busy_) {
        cancel_->flag = true;
        resolve_approval(2);
        return true;
      }
    }
    // Rebindable shortcuts (control characters stored in cfg_.keys).
    auto hotkey = [&](int code) { return code > 0 && e == Event::Character(char(code)); };
    if (hotkey(cfg_.keys.menu)) {
      if (!modal_shown_) open_settings();
      return true;
    }
    if (hotkey(cfg_.keys.reasoning)) {  // toggle reasoning
      cfg_.show_reasoning = !cfg_.show_reasoning;
      cfg_dirty_ = true;
      return true;
    }
    if (hotkey(cfg_.keys.model)) {  // cycle model
      cycle_model();
      return true;
    }
    if (hotkey(cfg_.keys.editor)) {  // compose in $EDITOR
      if (!busy_) open_external_editor();
      return true;
    }
    if (e == Event::ArrowUp && !input_history_.empty()) {
      if (hist_idx_ < 0)
        hist_idx_ = static_cast<int>(input_history_.size()) - 1;
      else if (hist_idx_ > 0)
        --hist_idx_;
      input_text_ = input_history_[hist_idx_];
      return true;
    }
    if (e == Event::ArrowDown && hist_idx_ >= 0) {
      if (hist_idx_ + 1 < static_cast<int>(input_history_.size())) {
        ++hist_idx_;
        input_text_ = input_history_[hist_idx_];
      } else {
        hist_idx_ = -1;
        input_text_.clear();
      }
      return true;
    }

    int total = transcript_size();
    if (e == Event::PageUp) {
      follow_ = false;
      focus_idx_ -= 5;
      return true;
    }
    if (e == Event::PageDown) {
      focus_idx_ += 5;
      if (focus_idx_ >= total - 1) follow_ = true;
      return true;
    }
    if (e == Event::Home) {
      follow_ = false;
      focus_idx_ = 0;
      return true;
    }
    if (e == Event::End) {
      follow_ = true;
      return true;
    }
    if (e.is_mouse()) {
      if (e.mouse().button == Mouse::WheelUp) {
        follow_ = false;
        focus_idx_ -= 2;
        return true;
      }
      if (e.mouse().button == Mouse::WheelDown) {
        focus_idx_ += 2;
        if (focus_idx_ >= total - 1) follow_ = true;
        return true;
      }
    }
    return ComponentBase::OnEvent(e);
  }

  void open_external_editor() {
    std::string tmp = "/tmp/f-chat-prompt-" + std::to_string(getpid()) + ".md";
    {
      std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
      f << input_text_;
    }
    const char* ed = std::getenv("VISUAL");
    if (!ed || !*ed) ed = std::getenv("EDITOR");
    if (!ed || !*ed) ed = "vi";
    std::string cmd = std::string(ed) + " " + tmp;
    screen_.WithRestoredIO([&] {
      int rc = std::system(cmd.c_str());
      (void)rc;
    })();
    std::ifstream f(tmp, std::ios::binary);
    if (f) {
      std::ostringstream ss;
      ss << f.rdbuf();
      input_text_ = trim(ss.str());
    }
    std::remove(tmp.c_str());
  }

  int transcript_size() {
    std::lock_guard<std::mutex> lk(mu_);
    int extra = 0;
    if (busy_)
      extra = (!live_content_.empty() || !live_reasoning_.empty()) ? 2 : 0;
    return static_cast<int>(entries_.size()) + extra + 1;
  }

  void post() { screen_.PostEvent(Event::Custom); }
  void post_throttled() {
    auto now = std::chrono::steady_clock::now();
    if (now - last_post_ > std::chrono::milliseconds(40)) {
      last_post_ = now;
      post();
    }
  }

  void cycle_model() {
    if (models_.empty()) return;
    size_t idx = 0;
    for (size_t i = 0; i < models_.size(); ++i)
      if (models_[i] == api_->model()) idx = i;
    api_->set_model(models_[(idx + 1) % models_.size()]);
    std::lock_guard<std::mutex> lk(mu_);
    entries_.push_back({Entry::Status, "model → " + api_->model()});
  }

  // ---- Ctrl+P settings palette ----
  void status_line(const std::string& s) {
    std::lock_guard<std::mutex> lk(mu_);
    entries_.push_back({Entry::Status, s});
  }

  // Point the live client at `url`/`key`, keeping a model both servers have.
  bool switch_endpoint(const std::string& url, const std::string& key, std::string* err) {
    auto fresh = std::make_unique<ApiClient>(url, key, api_->model(), cfg_.max_tokens,
                                             cfg_.temperature);
    fresh->set_thinking(cfg_.thinking_level);
    std::string e;
    auto ms = fresh->list_models(&e);
    if (ms.empty()) {
      if (err) *err = e.empty() ? "unreachable" : e;
      return false;
    }
    bool have = false;
    for (auto& m : ms)
      if (m == fresh->model()) have = true;
    if (!have) fresh->set_model(ms.front());
    api_ = std::move(fresh);
    models_ = std::move(ms);
    if (err) err->clear();
    return true;
  }

  void set_tool_enabled(const std::string& name, bool on) {
    std::vector<std::string> keep;
    std::istringstream iss(cfg_.disabled_tools);
    std::string item;
    while (std::getline(iss, item, ',')) {
      item.erase(std::remove_if(item.begin(), item.end(),
                                [](unsigned char c) { return c == ' ' || c == '\t'; }),
                 item.end());
      if (!item.empty() && item != name) keep.push_back(item);
    }
    if (!on) keep.push_back(name);
    cfg_.disabled_tools.clear();
    for (size_t i = 0; i < keep.size(); ++i) {
      if (i) cfg_.disabled_tools += ",";
      cfg_.disabled_tools += keep[i];
    }
    cfg_dirty_ = true;
  }

  bool rebind_key(int old_code, int new_code) {
    int* slots[] = {&cfg_.keys.menu, &cfg_.keys.editor, &cfg_.keys.reasoning,
                    &cfg_.keys.model};
    if (new_code != 0)
      for (int* s : slots)
        if (*s == new_code) return false;  // already used by another action
    for (int* s : slots)
      if (*s == old_code) *s = new_code;
    cfg_dirty_ = true;
    return true;
  }

  void build_settings() {
    auto p = std::make_shared<SettingsPanel>();
    p->set_title("settings");
    p->set_editable([this] { return !busy_; });
    p->set_blocked("busy — stop the turn (Esc) before changing this");
    p->set_hooks([this] { close_popup(); },
                 [this] {
                   bool ok = cfg_.save();
                   cfg_dirty_ = ok ? false : true;
                   if (settings_) {
                     settings_->set_dirty(!ok);
                     settings_->note(ok ? "saved " + Config::config_path()
                                       : "failed to write " + Config::config_path());
                   }
                   status_line(ok ? "settings saved → " + Config::config_path()
                                  : "failed to write " + Config::config_path());
                 },
                 nullptr);

    auto row = [&p](SettingsPanel::Row r) { p->add(std::move(r)); };

    // ---- model ----
    {
      SettingsPanel::Row r;
      r.label = "model";
      r.section = "model";
      r.kind = SettingsPanel::Submenu;
      r.value = [this] { return api_->model(); };
      r.items_fn = [this] {
        std::vector<SettingsPanel::Item> out;
        for (auto& m : models_)
          out.push_back({m, m == api_->model() ? "← current" : "", [this, m] {
                                                    api_->set_model(m);
                                                    cfg_.model = m;
                                                    cfg_dirty_ = true;
                                                    status_line("model → " + m);
                                                  }});
        if (models_.empty())
          out.push_back({"(no models from endpoint)", "", [] {}});
        return out;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "model name";
      r.section = "model";
      r.kind = SettingsPanel::Text;
      r.hint = "type any id";
      r.value = [] { return std::string("edit"); };
      r.initial = [this] { return api_->model(); };
      r.commit = [this](const std::string& s) {
        std::string v = trim(s);
        if (v.empty()) return;
        api_->set_model(v);
        cfg_.model = v;
        cfg_dirty_ = true;
        status_line("model → " + v);
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "max tool rounds";
      r.section = "model";
      r.kind = SettingsPanel::Number;
      r.hint = "per turn";
      r.value = [this] { return std::to_string(cfg_.max_tool_rounds); };
      r.adjust = [this](int d) {
        cfg_.max_tool_rounds = std::clamp(cfg_.max_tool_rounds + (d > 0 ? 5 : -5), 1, 200);
        cfg_dirty_ = true;
      };
      r.commit = [this](const std::string& s) {
        cfg_.max_tool_rounds = std::clamp(std::atoi(s.c_str()), 1, 1000);
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "max tokens";
      r.section = "model";
      r.kind = SettingsPanel::Number;
      r.hint = "0 = server default";
      r.value = [this] {
        return cfg_.max_tokens > 0 ? std::to_string(cfg_.max_tokens) : std::string("unset");
      };
      r.adjust = [this](int d) {
        cfg_.max_tokens = std::clamp(cfg_.max_tokens + (d > 0 ? 256 : -256), 0, 32000);
        api_->set_generation(cfg_.max_tokens, cfg_.temperature);
        cfg_dirty_ = true;
      };
      r.commit = [this](const std::string& s) {
        cfg_.max_tokens = std::clamp(std::atoi(s.c_str()), 0, 1000000);
        api_->set_generation(cfg_.max_tokens, cfg_.temperature);
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "temperature";
      r.section = "model";
      r.kind = SettingsPanel::Number;
      r.hint = "steps of 0.1";
      r.value = [this] {
        if (cfg_.temperature < 0) return std::string("unset");
        char buf[16];
        std::snprintf(buf, sizeof buf, "%.2f", cfg_.temperature);
        return std::string(buf);
      };
      r.adjust = [this](int d) {
        cfg_.temperature =
            std::clamp(cfg_.temperature + (d > 0 ? 0.1 : -0.1), 0.0, 2.0);
        api_->set_generation(cfg_.max_tokens, cfg_.temperature);
        cfg_dirty_ = true;
      };
      r.commit = [this](const std::string& s) {
        cfg_.temperature = std::clamp(std::atof(s.c_str()), 0.0, 2.0);
        api_->set_generation(cfg_.max_tokens, cfg_.temperature);
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    {
      // Probe once per endpoint+model per palette open; results cached.
      const std::string key = api_->base_url() + "|" + api_->model();
      if (key != thinking_probe_key_) {
        thinking_probe_key_ = key;
        auto caps = probe_thinking(api_->base_url(), api_->model(), cfg_.api_key);
        thinking_levels_ = caps.levels;
        thinking_supported_ = caps.supported;
      }
      SettingsPanel::Row r;
      r.label = "thinking level";
      r.section = "model";
      r.kind = SettingsPanel::Submenu;
      r.hint = "reasoning effort";
      r.safe_while_busy = true;
      r.value = [this] {
        return cfg_.thinking_level.empty() || cfg_.thinking_level == "auto"
                   ? std::string("auto")
                   : cfg_.thinking_level;
      };
      r.items_fn = [this] {
        std::vector<SettingsPanel::Item> out;
        if (!thinking_supported_) {
          out.push_back({"(unsupported by this model)", "", [] {}});
          return out;
        }
        auto options = std::vector<std::string>{"auto", "none"};
        for (auto& l : thinking_levels_) {
          if (l != "auto" && l != "none" &&
              std::find(options.begin(), options.end(), l) == options.end())
            options.push_back(l);
        }
        auto cur = cfg_.thinking_level.empty() ? "auto" : cfg_.thinking_level;
        if (cur != "auto" && cur != "none" &&
            std::find(options.begin(), options.end(), cur) == options.end())
          options.push_back(cur);
        for (auto& lv : options) {
          out.push_back({lv, lv == cur ? "← current" : "", [this, lv] {
                                          cfg_.thinking_level = lv;
                                          api_->set_thinking(lv);
                                          cfg_dirty_ = true;
                                          status_line("thinking level → " + lv);
                                        }});
        }
        return out;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "system prompt";
      r.section = "model";
      r.kind = SettingsPanel::Text;
      r.value = [] { return std::string("edit"); };
      r.initial = [this] { return cfg_.system_prompt; };
      r.commit = [this](const std::string& s) {
        std::string v = trim(s);
        if (v.empty()) return;
        cfg_.system_prompt = v;
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "reset system prompt";
      r.section = "model";
      r.kind = SettingsPanel::Action;
      r.activate = [this] {
        cfg_.system_prompt = default_system_prompt();
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }

    // ---- connection ----
    {
      SettingsPanel::Row r;
      r.label = "primary endpoint";
      r.section = "connection";
      r.kind = SettingsPanel::Text;
      r.value = [this] { return cfg_.endpoint; };
      r.initial = [this] { return cfg_.endpoint; };
      r.commit = [this](const std::string& s) {
        std::string v = trim(s);
        if (v.empty()) return;
        cfg_.endpoint = v;
        cfg_dirty_ = true;
        std::string err;
        if (switch_endpoint(v, cfg_.api_key, &err))
          status_line("endpoint → " + v);
        else
          status_line("endpoint saved, not reachable: " + err);
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "ollama endpoint";
      r.section = "connection";
      r.kind = SettingsPanel::Text;
      r.value = [this] { return cfg_.ollama_endpoint; };
      r.initial = [this] { return cfg_.ollama_endpoint; };
      r.commit = [this](const std::string& s) {
        std::string v = trim(s);
        if (v.empty()) return;
        cfg_.ollama_endpoint = v;
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "use endpoint";
      r.section = "connection";
      r.kind = SettingsPanel::Submenu;
      r.hint = "switch live client";
      r.value = [this] { return parse_url(api_->base_url()).host; };
      r.items_fn = [this] {
        return std::vector<SettingsPanel::Item>{
            {cfg_.endpoint, "primary", [this] {
                                        std::string err;
                                        if (switch_endpoint(cfg_.endpoint, cfg_.api_key, &err))
                                          status_line("endpoint → " + cfg_.endpoint);
                                        else
                                          status_line("unreachable: " + err);
                                      }},
            {cfg_.ollama_endpoint, "ollama", [this] {
                                               std::string err;
                                               if (switch_endpoint(cfg_.ollama_endpoint, "", &err))
                                                 status_line("endpoint → " + cfg_.ollama_endpoint);
                                               else
                                                 status_line("unreachable: " + err);
                                             }},
        };
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "api key";
      r.section = "connection";
      r.kind = SettingsPanel::Text;
      r.hint = "bearer token";
      r.value = [this] { return cfg_.api_key.empty() ? std::string("unset") : std::string("set"); };
      r.initial = [this] { return cfg_.api_key; };
      r.commit = [this](const std::string& s) {
        cfg_.api_key = trim(s);
        cfg_dirty_ = true;
        std::string err;
        switch_endpoint(api_->base_url(), cfg_.api_key, &err);
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "tavily key";
      r.section = "connection";
      r.kind = SettingsPanel::Text;
      r.hint = "web_search backend";
      r.value = [this] { return cfg_.tavily_api_key.empty() ? std::string("unset") : std::string("set"); };
      r.initial = [this] { return cfg_.tavily_api_key; };
      r.commit = [this](const std::string& s) {
        cfg_.tavily_api_key = trim(s);
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }

    // ---- tools ----
    {
      SettingsPanel::Row r;
      r.label = "tools";
      r.section = "tools";
      r.kind = SettingsPanel::Submenu;
      r.hint = "per tool";
      r.value = [this] {
        int on = 0;
        for (auto& n : tool_names())
          if (cfg_.tool_enabled(n)) ++on;
        return std::to_string(on) + "/" + std::to_string(tool_names().size());
      };
      r.items_fn = [this] {
        std::vector<SettingsPanel::Item> out;
        for (auto& n : tool_names()) {
          bool on = cfg_.tool_enabled(n);
          out.push_back({n, on ? "on" : "off", [this, n] { set_tool_enabled(n, !cfg_.tool_enabled(n)); }});
        }
        return out;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "tools enabled";
      r.section = "tools";
      r.kind = SettingsPanel::Toggle;
      r.hint = "all at once";
      r.value = [this] { return std::string(cfg_.tools_enabled ? "on" : "off"); };
      r.adjust = [this](int) {
        cfg_.tools_enabled = !cfg_.tools_enabled;
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "shell timeout";
      r.section = "tools";
      r.kind = SettingsPanel::Number;
      r.value = [this] { return std::to_string(cfg_.shell_timeout_sec) + "s"; };
      r.adjust = [this](int d) {
        cfg_.shell_timeout_sec = std::clamp(cfg_.shell_timeout_sec + (d > 0 ? 15 : -15), 5, 600);
        cfg_dirty_ = true;
      };
      r.commit = [this](const std::string& s) {
        cfg_.shell_timeout_sec = std::clamp(std::atoi(s.c_str()), 1, 3600);
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "search results";
      r.section = "tools";
      r.kind = SettingsPanel::Number;
      r.value = [this] { return std::to_string(cfg_.search_max_results); };
      r.adjust = [this](int d) {
        cfg_.search_max_results = std::clamp(cfg_.search_max_results + d, 1, 10);
        cfg_dirty_ = true;
      };
      r.commit = [this](const std::string& s) {
        cfg_.search_max_results = std::clamp(std::atoi(s.c_str()), 1, 20);
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "auto-approve (yolo)";
      r.section = "tools";
      r.kind = SettingsPanel::Toggle;
      r.safe_while_busy = true;
      r.value = [this] { return std::string(session_auto_approve_ ? "on" : "off"); };
      r.adjust = [this](int) {
        session_auto_approve_ = !session_auto_approve_;
        cfg_.yolo = session_auto_approve_;
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }

    // ---- interface ----
    {
      SettingsPanel::Row r;
      r.label = "show reasoning";
      r.section = "interface";
      r.kind = SettingsPanel::Toggle;
      r.safe_while_busy = true;
      r.value = [this] { return std::string(cfg_.show_reasoning ? "on" : "off"); };
      r.adjust = [this](int) {
        cfg_.show_reasoning = !cfg_.show_reasoning;
        cfg_dirty_ = true;
      };
      row(std::move(r));
    }
    auto add_key = [&](const char* label, int Keybinds::*slot) {
      SettingsPanel::Row r;
      r.label = label;
      r.section = "interface";
      r.kind = SettingsPanel::Rebind;
      r.hint = "Enter to rebind";
      r.value = [this, slot] { return Keybinds::label(cfg_.keys.*slot); };
      r.set_key = [this, slot](int code) { return rebind_key(cfg_.keys.*slot, code); };
      row(std::move(r));
    };
    add_key("key · settings", &Keybinds::menu);
    add_key("key · editor", &Keybinds::editor);
    add_key("key · reasoning", &Keybinds::reasoning);
    add_key("key · cycle model", &Keybinds::model);

    // ---- session ----
    {
      SettingsPanel::Row r;
      r.label = "save settings";
      r.section = "session";
      r.kind = SettingsPanel::Action;
      r.safe_while_busy = true;
      r.hint = Config::config_path();
      r.value = [this] { return cfg_dirty_ ? std::string("● unsaved") : std::string(""); };
      r.activate = [this] {
        if (cfg_.save()) {
          cfg_dirty_ = false;
          status_line("settings saved → " + Config::config_path());
        } else {
          status_line("failed to write " + Config::config_path());
        }
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "sessions";
      r.section = "session";
      r.kind = SettingsPanel::Submenu;
      r.hint = "load a saved chat";
      r.value = [this] { return session_id_.empty() ? std::string("none") : session_id_; };
      r.items_fn = [this] {
        std::vector<SettingsPanel::Item> out;
        auto list = list_sessions();
        for (size_t i = 0; i < list.size() && i < 25; ++i) {
          std::string prev = list[i].preview;
          if (prev.size() > 34) prev = prev.substr(0, 33) + "…";
          out.push_back({list[i].id + "  " + list[i].updated, prev,
                         [this, id = list[i].id] {
                           close_popup();
                           load_into_ui(id);
                           follow_ = true;
                         }});
        }
        if (out.empty()) out.push_back({"(no saved sessions)", "", [] {}});
        return out;
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "save session";
      r.section = "session";
      r.kind = SettingsPanel::Action;
      r.safe_while_busy = true;
      r.activate = [this] { autosave(); };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "compact context";
      r.section = "session";
      r.kind = SettingsPanel::Action;
      r.close_on_activate = true;
      r.hint = "summarize history";
      r.activate = [this] {
        bool empty;
        {
          std::lock_guard<std::mutex> lk(mu_);
          empty = history_.empty();
        }
        if (empty)
          status_line("nothing to compact");
        else
          start_turn(true);
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "clear transcript";
      r.section = "session";
      r.kind = SettingsPanel::Action;
      r.activate = [this] {
        std::lock_guard<std::mutex> lk(mu_);
        entries_.clear();
        history_.clear();
        session_id_.clear();
        last_prompt_tokens_ = 0;
        workspace_ctx_ = build_workspace_context();
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "refresh workspace ctx";
      r.section = "session";
      r.kind = SettingsPanel::Action;
      r.hint = "AGENTS.md · git";
      r.activate = [this] {
        workspace_ctx_ = build_workspace_context();
        status_line("workspace context refreshed");
      };
      row(std::move(r));
    }
    {
      SettingsPanel::Row r;
      r.label = "quit f-chat";
      r.section = "session";
      r.kind = SettingsPanel::Action;
      r.safe_while_busy = true;
      r.activate = [this] {
        close_popup();
        screen_.Exit();
      };
      row(std::move(r));
    }

    p->rebuild();
    settings_ = p;
    modal_ = settings_;
    modal_is_settings_ = true;
    modal_shown_ = true;
  }

  void open_settings() { build_settings(); }

  void open_resume_picker(std::vector<SessionMeta> list) {
    std::error_code ec;
    std::string cwd = std::filesystem::current_path(ec).string();
    std::stable_partition(list.begin(), list.end(),
                          [&](const SessionMeta& m) { return m.cwd == cwd; });

    auto p = std::make_shared<SettingsPanel>();
    p->set_title("resume session");
    p->set_footer("↑/↓ move · Enter resume · type to filter · Esc close");
    p->set_hooks([this] { close_popup(); }, nullptr, nullptr);

    int selected = 0;
    for (size_t i = 0; i < list.size() && i < 50; ++i) {
      const auto& s = list[i];
      bool here = (s.cwd == cwd);
      bool current = (s.id == session_id_);
      if (current) selected = static_cast<int>(i);

      SettingsPanel::Row r;
      r.section = here ? "this directory" : "other directories";
      r.label = s.preview + (current ? " ●" : "");
      r.hint = here ? s.id
                    : ("[" + std::filesystem::path(s.cwd).filename().string() +
                       "] " + s.id);
      std::string updated = s.updated;
      r.value = [updated] { return updated; };
      r.kind = SettingsPanel::Action;
      std::string id = s.id;
      r.activate = [this, id] {
        close_popup();
        load_into_ui(id);
        follow_ = true;
      };
      p->add(std::move(r));
    }

    p->rebuild();
    p->set_selected(selected);
    settings_ = p;
    modal_ = settings_;
    modal_is_settings_ = true;
    modal_shown_ = true;
  }

  // ---- popup dialogs ----
  void close_popup() {
    modal_shown_ = false;
    modal_is_approval_ = false;
    modal_is_settings_ = false;
    modal_ = nullptr;
    modal_items_.clear();
  }

  static bool is_confirm(Event e) {
    return e == Event::Character('\r') || e == Event::Character('\n');
  }

  Element popup_shell(const std::string& title, Elements body, int max_height) {
    Elements out;
    out.push_back(hbox({text(" ▍ ") | bold | color(0x61afef_rgb),
                        text(title) | bold | color(0x61afef_rgb), filler()}));
    out.push_back(separator());
    for (auto& b : body) out.push_back(std::move(b));
    out.push_back(text(""));
    int term = ftxui::Terminal::Size().dimy;
    return vbox(out) | border | bgcolor(0x1e2227_rgb) |
           size(WIDTH, LESS_THAN, std::max(44, ftxui::Terminal::Size().dimx - 6)) |
           size(HEIGHT, LESS_THAN, std::max(8, std::min(max_height, term - 4)));
  }

  // Generic one-shot list picker, built on the same palette as Ctrl+P.
  void open_picker(const std::string& title, std::vector<SettingsPanel::Item> items,
                   int selected = 0) {
    if (items.empty()) return;
    auto p = std::make_shared<SettingsPanel>();
    p->set_title(title);
    p->set_footer("↑/↓ move · Enter pick · type to filter · Esc cancel");
    p->set_hooks([this] { close_popup(); }, nullptr, nullptr);
    for (auto& it : items) {
      SettingsPanel::Row r;
      r.label = it.label;
      r.hint = it.note;
      r.kind = SettingsPanel::Action;
      r.activate = it.run;
      r.close_on_activate = true;
      p->add(std::move(r));
    }
    p->rebuild();
    p->set_selected(std::clamp(selected, 0, static_cast<int>(items.size()) - 1));
    settings_ = p;
    modal_ = settings_;
    modal_is_settings_ = true;
    modal_shown_ = true;
  }

  // Single-field editor, same palette styling.
  void open_editor(const std::string& title, const std::string& initial,
                   std::function<void(std::string)> on_ok) {
    auto p = std::make_shared<SettingsPanel>();
    p->set_title(title);
    p->set_editable([] { return true; });
    p->set_hooks([this] { close_popup(); }, nullptr, nullptr);
    SettingsPanel::Row r;
    r.label = "value";
    r.kind = SettingsPanel::Text;
    r.initial = [initial] { return initial; };
    r.commit = [on_ok](const std::string& s) {
      if (on_ok) on_ok(s);
    };
    p->add(std::move(r));
    p->rebuild();
    p->set_selected(0);
    p->OnEvent(Event::Return);  // jump straight into the text field
    settings_ = p;
    modal_ = settings_;
    modal_is_settings_ = true;
    modal_shown_ = true;
  }

  // Keys & commands reference: Enter on a command drops it into the input line.
  void open_help() {
    auto p = std::make_shared<SettingsPanel>();
    p->set_title("help · keys & commands");
    p->set_footer("Enter on a command edits it · type to filter · Esc close");
    p->set_hooks([this] { close_popup(); }, nullptr, nullptr);
    auto key = [&](const char* k, const char* what) {
      SettingsPanel::Row r;
      r.section = "keys";
      r.label = k;
      r.value = [w = std::string(what)] { return w; };
      r.kind = SettingsPanel::Action;
      p->add(std::move(r));
    };
    auto cmd = [&](const char* c, const char* what) {
      SettingsPanel::Row r;
      r.section = "commands";
      r.label = c;
      r.hint = what;
      r.kind = SettingsPanel::Action;
      r.close_on_activate = true;
      std::string text = c;
      r.activate = [this, text] {
        input_text_ = text + " ";
        post();
      };
      p->add(std::move(r));
    };
    key("Enter", "send");
    key("Esc", "stop stream / back / close");
    key("↑ / ↓", "prompt history");
    key("PgUp/PgDn", "scrollback");
    key("Ctrl+C", "stop (busy) / quit");
    key(Keybinds::label(cfg_.keys.menu).c_str(), "settings menu");
    key(Keybinds::label(cfg_.keys.editor).c_str(), "compose in $EDITOR");
    key(Keybinds::label(cfg_.keys.reasoning).c_str(), "show/hide reasoning");
    key(Keybinds::label(cfg_.keys.model).c_str(), "cycle model");
    cmd("/settings", "interactive settings menu");
    cmd("/model", "show current model");
    cmd("/models", "pick a model");
    cmd("/prompt", "edit system prompt");
    cmd("/remote", "switch to the primary endpoint");
    cmd("/ollama", "switch to local ollama");
    cmd("/yolo", "auto-approve mutating tools");
    cmd("/reasoning", "toggle reasoning display");
    cmd("/compact", "summarize history to save context");
    cmd("/save", "save this session");
    cmd("/load", "resume a saved session");
    cmd("/diff", "git diff --stat");
    cmd("/copy", "copy last reply (OSC 52)");
    cmd("/clear", "new conversation");
    cmd("/quit", "exit");
    p->rebuild();
    settings_ = p;
    modal_ = settings_;
    modal_is_settings_ = true;
    modal_shown_ = true;
  }

  void resolve_approval(int decision) {
    {
      std::lock_guard<std::mutex> lk(approval_mu_);
      if (!approval_.active) return;
      approval_.decision = decision;
      approval_.decided = true;
    }
    approval_cv_.notify_all();
  }

  void open_approval(const ToolPreview& prev) {
    modal_items_ = {"Allow once (y)", "Allow all this session (a)", "Deny (n / Esc)"};
    modal_sel_ = 0;
    auto prev_sp = std::make_shared<ToolPreview>(prev);
    auto menu = Menu(&modal_items_, &modal_sel_);
    auto inner = Renderer([this, prev_sp, menu] {
      Elements body;
      if (!prev_sp->diff.empty()) {
        body.push_back(render_diff(prev_sp->diff, 16) | yframe);
        body.push_back(separator());
      } else {
        body.push_back(text(" " + prev_sp->summary));
      }
      body.push_back(hbox({text(" "), menu->Render() | flex}));
      body.push_back(text(" y allow · a allow all · n/Esc deny · Enter confirm ") | dim);
      return popup_shell("approve · " + prev_sp->title, std::move(body), 28);
    });
    modal_ = CatchEvent(inner, [this, menu](Event e) {
      auto finish = [this](int dec) {
        close_popup();
        resolve_approval(dec);
      };
      if (e == Event::Character('y') || e == Event::Character('Y')) {
        finish(0);
        return true;
      }
      if (e == Event::Character('a') || e == Event::Character('A')) {
        finish(1);
        return true;
      }
      if (e == Event::Character('n') || e == Event::Character('N')) {
        finish(2);
        return true;
      }
      if (is_confirm(e)) {
        finish(modal_sel_);
        return true;
      }
      return menu->OnEvent(e);
    });
    modal_is_approval_ = true;
    modal_shown_ = true;
  }

  // Called from worker_ thread; blocks until user decides or turn is canceled.
  bool request_approval(const ToolPreview& prev) {
    if (session_auto_approve_) return true;
    {
      std::lock_guard<std::mutex> lk(approval_mu_);
      approval_.preview = prev;
      approval_.active = true;
      approval_.modal_opened = false;
      approval_.decided = false;
      approval_.decision = 2;
    }
    post();

    std::unique_lock<std::mutex> lk(approval_mu_);
    approval_cv_.wait(lk, [&] { return approval_.decided || cancel_->canceled(); });
    int dec = cancel_->canceled() ? 2 : approval_.decision;
    approval_.active = false;
    approval_.modal_opened = false;
    lk.unlock();

    if (dec == 1) session_auto_approve_ = true;
    return dec == 0 || dec == 1;
  }

  // ---- session helpers ----
  void autosave() {
    std::vector<ChatMessage> snap;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (history_.empty()) return;
      snap = history_;
    }
    std::error_code ec;
    session_id_ = save_session(session_id_, std::filesystem::current_path(ec).string(),
                               api_->model(), snap);
  }

  void load_into_ui(const std::string& sid) {
    std::vector<ChatMessage> loaded;
    std::string model;
    if (!load_session(sid, loaded, &model)) return;
    std::lock_guard<std::mutex> lk(mu_);
    session_id_ = sid;
    history_ = std::move(loaded);
    entries_.clear();
    entries_.push_back({Entry::Status, "resumed session " + sid +
                                           (model.empty() ? "" : " (" + model + ")")});
    for (auto& m : history_) {
      if (m.role == "user")
        entries_.push_back({Entry::User, m.content});
      else if (m.role == "assistant" && !m.content.empty())
        entries_.push_back({Entry::Assistant, m.content});
      else if (m.role == "tool")
        entries_.push_back({Entry::Tool, "(tool result)"});
    }
    last_prompt_tokens_ = 0;
  }

  // ---- conversation ----
  void submit() {
    std::string text;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (busy_) return;
      text = input_text_;
      input_text_.clear();
    }
    text = trim(text);
    if (text.empty()) return;
    hist_idx_ = -1;
    if (input_history_.empty() || input_history_.back() != text)
      input_history_.push_back(text);
    if (text[0] == '/') {
      run_command(text);
      return;
    }

    std::vector<std::string> attached;
    std::string expanded = expand_file_mentions(text, &attached);
    {
      std::lock_guard<std::mutex> lk(mu_);
      entries_.push_back({Entry::User, text});
      if (!attached.empty()) {
        std::string list;
        for (size_t i = 0; i < attached.size(); ++i) {
          if (i) list += ", ";
          list += attached[i];
        }
        entries_.push_back({Entry::Status, "attached: " + list});
      }
      history_.push_back({"user", expanded, "", {}});
    }
    start_turn(false);
  }

  void start_turn(bool compact_mode) {
    cancel_ = std::make_shared<CancelToken>();
    if (worker_.joinable()) worker_.join();
    ticker_on_ = false;
    if (ticker_.joinable()) ticker_.join();
    {
      std::lock_guard<std::mutex> lk(mu_);
      busy_ = true;
      live_content_.clear();
      live_reasoning_.clear();
    }
    ticker_on_ = true;
    ticker_ = std::thread([this] {
      while (ticker_on_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        if (ticker_on_) post();
      }
    });
    worker_ = std::thread([this, compact_mode] {
      try {
        if (compact_mode)
          compact_loop();
        else
          worker_loop();
      } catch (const std::exception& ex) {
        std::lock_guard<std::mutex> lk(mu_);
        entries_.push_back({Entry::Error, std::string("internal error: ") + ex.what()});
        busy_ = false;
        post();
      }
      ticker_on_ = false;
    });
  }

  void compact_loop() {
    std::vector<ChatMessage> snapshot;
    {
      std::lock_guard<std::mutex> lk(mu_);
      snapshot = history_;
    }
    snapshot.push_back(
        {"user",
         "Summarize our conversation so far into a concise technical handoff "
         "(goal, files read/edited, key decisions, current state, next steps). "
         "Do not call tools.",
         "",
         {}});
    StreamCallbacks cb;
    TurnResult t = api_->stream_chat(snapshot, nlohmann::json::array(), cb, *cancel_);
    std::lock_guard<std::mutex> lk(mu_);
    if (!t.error.empty()) {
      entries_.push_back({Entry::Error, "compact failed: " + t.error});
    } else if (!t.canceled && !t.content.empty()) {
      history_.clear();
      history_.push_back({"user", "Summary of prior conversation:\n" + t.content, "", {}});
      history_.push_back({"assistant", "Understood. Ready to continue.", "", {}});
      last_prompt_tokens_ = t.usage.completion;
      entries_.push_back({Entry::Status, "conversation compacted"});
    }
    busy_ = false;
    post();
  }

  void worker_loop() {
    for (int iter = 0; iter < cfg_.max_tool_rounds; ++iter) {
      // Re-read each round so toggles made in the Ctrl+P panel apply mid-turn.
      auto tools = all_tools_schema(cfg_);

      std::vector<ChatMessage> snapshot;
      {
        std::lock_guard<std::mutex> lk(mu_);
        snapshot = history_;
      }
      // Rebuilt every round: keeps the clock current and tells the model
      // whether /yolo or "Allow all" just changed what it can do unprompted.
      std::string full_sys = cfg_.system_prompt + workspace_ctx_ +
                             build_runtime_context(session_auto_approve_, api_->model());
      if (!full_sys.empty())
        snapshot.insert(snapshot.begin(), {"system", full_sys, "", {}});

      StreamCallbacks cb;
      cb.on_content = [&](const std::string& s) {
        std::lock_guard<std::mutex> lk(mu_);
        live_content_ += s;
        post_throttled();
      };
      cb.on_reasoning = [&](const std::string& s) {
        std::lock_guard<std::mutex> lk(mu_);
        live_reasoning_ += s;
        post_throttled();
      };

      TurnResult t = api_->stream_chat(snapshot, tools, cb, *cancel_);

      {
        std::lock_guard<std::mutex> lk(mu_);
        if (t.usage.prompt > 0) last_prompt_tokens_ = t.usage.prompt;
        if (!live_reasoning_.empty())
          entries_.push_back({Entry::Reasoning, live_reasoning_});
        if (!live_content_.empty())
          entries_.push_back({Entry::Assistant, live_content_});
        live_content_.clear();
        live_reasoning_.clear();

        if (t.canceled) {
          if (!t.content.empty() || !t.tool_calls.empty())
            history_.push_back({"assistant", t.content, "", {}});
          entries_.push_back({Entry::Status, "stopped"});
          busy_ = false;
          post();
          return;
        }
        if (!t.error.empty()) {
          entries_.push_back({Entry::Error, t.error});
          busy_ = false;
          post();
          return;
        }
        if (!t.content.empty() || !t.tool_calls.empty())
          history_.push_back({"assistant", t.content, "", t.tool_calls});
        if (t.tool_calls.empty()) {
          busy_ = false;
          post();
          break;
        }
      }
      post();

      for (auto& tc : t.tool_calls) {
        if (cancel_->canceled()) break;
        ToolPreview prev = preview_tool_call(tc);

        if (tool_needs_approval(tc.name) && !request_approval(prev)) {
          std::lock_guard<std::mutex> lk(mu_);
          entries_.push_back({Entry::Tool, "denied: " + prev.summary});
          history_.push_back({"tool", "error: tool call denied by user", tc.id, {}});
          post();
          continue;
        }

        {
          std::lock_guard<std::mutex> lk(mu_);
          entries_.push_back({Entry::Tool, prev.summary + " …"});
        }
        post();

        ToolExecResult res = execute_tool(tc, cfg_, *cancel_);
        {
          std::lock_guard<std::mutex> lk(mu_);
          if (!entries_.empty() && entries_.back().kind == Entry::Tool)
            entries_.back().text = res.summary;
          else
            entries_.push_back({Entry::Tool, res.summary});
          if (!res.diff.empty()) entries_.push_back({Entry::Diff, res.diff});
          history_.push_back({"tool", res.output, tc.id, {}});
        }
        post();
      }
      if (cancel_->canceled()) {
        std::lock_guard<std::mutex> lk(mu_);
        entries_.push_back({Entry::Status, "stopped"});
        busy_ = false;
        post();
        return;
      }
    }

    {
      std::lock_guard<std::mutex> lk(mu_);
      if (busy_) {
        entries_.push_back({Entry::Status, "tool loop limit reached (" +
                                               std::to_string(cfg_.max_tool_rounds) + ")"});
        busy_ = false;
      }
    }
    autosave();
    post();
  }

  // ---- slash commands ----
  void run_command(const std::string& cmd) {
    std::istringstream iss(cmd);
    std::string name, arg;
    iss >> name >> arg;

    if (name == "/compact") {
      bool empty;
      {
        std::lock_guard<std::mutex> lk(mu_);
        empty = history_.empty();
        if (empty) entries_.push_back({Entry::Status, "nothing to compact"});
      }
      if (!empty) start_turn(true);
      return;
    }

    std::unique_lock<std::mutex> lk(mu_);
    auto status = [this](std::string s) {
      entries_.push_back({Entry::Status, std::move(s)});
    };
    if (name == "/help") {
      lk.unlock();
      open_help();
      return;
    } else if (name == "/clear") {
      entries_.clear();
      history_.clear();
      session_id_.clear();
      last_prompt_tokens_ = 0;
      workspace_ctx_ = build_workspace_context();
    } else if (name == "/quit") {
      screen_.Exit();
    } else if (name == "/yolo") {
      session_auto_approve_ = !session_auto_approve_;
      status(session_auto_approve_ ? "auto-approve ON (YOLO)" : "auto-approve OFF");
    } else if (name == "/diff") {
      std::string d = run_quick_cmd("git diff --stat 2>&1", 4096);
      status(d.empty() ? "working tree clean" : "\n" + d);
    } else if (name == "/copy") {
      std::string last;
      for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
        if (it->kind == Entry::Assistant) {
          last = it->text;
          break;
        }
      }
      if (last.empty()) {
        status("no assistant response to copy");
      } else {
        copy_osc52(last);
        status("copied last response to clipboard (" + std::to_string(last.size()) +
               " bytes)");
      }
    } else if (name == "/save") {
      std::error_code ec;
      std::string id = arg.empty() ? session_id_ : arg;
      session_id_ = save_session(id, std::filesystem::current_path(ec).string(),
                                 api_->model(), history_);
      status("saved session: " + session_id_);
    } else if (name == "/resume" || name == "/load") {
      auto list = list_sessions();
      if (list.empty()) {
        status("no saved sessions");
      } else if (!arg.empty()) {
        std::string match;
        for (auto& s : list) {
          if (s.id == arg || s.id.rfind(arg, 0) == 0) {
            match = s.id;
            break;
          }
        }
        if (match.empty()) {
          status("session not found: " + arg);
        } else {
          lk.unlock();
          load_into_ui(match);
          follow_ = true;
          return;
        }
      } else {
        lk.unlock();
        open_resume_picker(std::move(list));
        return;
      }
    } else if (name == "/reasoning") {
      cfg_.show_reasoning = !cfg_.show_reasoning;
      status(cfg_.show_reasoning ? "reasoning shown" : "reasoning hidden");
    } else if (name == "/model") {
      if (arg.empty()) {
        status("current model: " + api_->model());
        if (!models_.empty())
          status("available: " + [&] {
            std::string s;
            for (size_t i = 0; i < models_.size() && i < 20; ++i) {
              if (i) s += ", ";
              s += models_[i];
            }
            return s;
          }());
      } else {
        api_->set_model(arg);
        status("model → " + arg);
      }
    } else if (name == "/models") {
      std::string err;
      models_ = api_->list_models(&err);
      if (models_.empty()) {
        status("no models (" + err + ")");
      } else {
        int cur = 0;
        for (size_t i = 0; i < models_.size(); ++i)
          if (models_[i] == api_->model()) cur = static_cast<int>(i);
        std::vector<SettingsPanel::Item> items;
        for (auto& m : models_)
          items.push_back({m, m == api_->model() ? "← current" : "",
                           [this, m] {
                             api_->set_model(m);
                             cfg_.model = m;
                             cfg_dirty_ = true;
                             status_line("model → " + m);
                           }});
        lk.unlock();
        open_picker("models · " + api_->base_url(), std::move(items), cur);
        return;
      }
    } else if (name == "/prompt") {
      std::string cur_prompt = cfg_.system_prompt;
      lk.unlock();
      open_editor("system prompt", cur_prompt, [this](std::string s) {
        s = trim(s);
        std::lock_guard<std::mutex> l2(mu_);
        if (s.empty()) {
          entries_.push_back({Entry::Status, "system prompt unchanged (empty)"});
          return;
        }
        close_popup();
        cfg_.system_prompt = s;
        cfg_dirty_ = true;
        std::string head = s.substr(0, std::min<size_t>(s.size(), 80));
        entries_.push_back(
            {Entry::Status,
             "system prompt → " + head + (s.size() > 80 ? " …" : "")});
      });
      return;
    } else if (name == "/ollama" || name == "/remote") {
      std::string url = name == "/ollama" ? cfg_.ollama_endpoint : cfg_.endpoint;
      std::string key = name == "/ollama" ? "" : cfg_.api_key;
      std::string err;
      if (switch_endpoint(url, key, &err)) {
        status("endpoint → " + url + "  (model: " + api_->model() + ")");
      } else {
        status("endpoint unreachable: " + err);
      }
    } else if (name == "/settings" || name == "/config" || name == "/menu") {
      status("settings — ↑/↓ move · ←/→ adjust · Enter open · Ctrl+D save · Esc close");
      lk.unlock();
      open_settings();
      return;
    } else {
      status("unknown command: " + name + "  (try /help)");
    }
  }
};

int run_ui(Config cfg, std::string resume_session_id) {
  auto app = Make<ChatApp>(std::move(cfg), std::move(resume_session_id));
  return app->run(app);
}

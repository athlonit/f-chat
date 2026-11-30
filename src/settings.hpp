#pragma once
#include <functional>
#include <string>
#include <vector>

#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

// Interactive settings palette (opened with Ctrl+P). Rows are described by the
// owner (see ChatApp::open_settings); the panel only handles navigation,
// filtering, sub-lists, inline text editing and key rebinding.
class SettingsPanel : public ftxui::ComponentBase {
 public:
  enum Kind { Action, Toggle, Number, Text, Submenu, Rebind };

  struct Item {
    std::string label;
    std::string note;
    std::function<void()> run;
  };

  struct Row {
    std::string label;
    std::string section;
    Kind kind = Action;
    std::string hint;                                    // static dim suffix
    std::function<std::string()> value;                  // right-aligned value
    std::function<void()> activate;                      // Enter
    std::function<void(int delta)> adjust;               // Left / Right
    std::vector<Item> items;                             // static Submenu contents
    std::function<std::vector<Item>()> items_fn;         // dynamic Submenu contents
    std::function<std::string()> initial;                // Text: start value
    std::function<void(const std::string&)> commit;      // Text: Enter
    std::function<bool(int code)> set_key;               // key rebinding row
    // Close the panel after Enter runs `activate` (pickers, quit).
    bool close_on_activate = false;
    // Mutable even while a turn is streaming (e.g. show reasoning, yolo).
    bool safe_while_busy = false;
  };

  void add(Row r) { rows_.push_back(std::move(r)); }
  void set_title(std::string t) { title_ = std::move(t); }
  void set_footer(std::string f) { footer_ = std::move(f); }
  void set_selected(int idx) { sel_ = idx; }
  // When false, every mutation is refused with a note (e.g. while streaming).
  void set_editable(std::function<bool()> fn) { editable_ = std::move(fn); }
  void set_blocked(std::string msg) { blocked_msg_ = std::move(msg); }
  // `rebuild` recomputes row state (values, submenu contents) after a change.
  void set_hooks(std::function<void()> on_close, std::function<void()> on_save,
                 std::function<void()> rebuild) {
    on_close_ = std::move(on_close);
    on_save_ = std::move(on_save);
    rebuild_ = std::move(rebuild);
  }
  void note(const std::string& s) { note_ = s; }
  bool dirty() const { return dirty_; }
  void set_dirty(bool d) { dirty_ = d; }
  // Recompute the filtered row list (call after changing the filter or rows).
  void rebuild();
  void rebuild_sub();
  // True when Esc means "back / clear filter" rather than "close the panel".
  bool handles_escape() const { return view_ != Main || !filter_.empty(); }

  ftxui::Element Render() override;
  bool OnEvent(ftxui::Event e) override;

 private:
  enum View { Main, SubList, TextInput, CaptureKey };

  void move(int delta);
  int visible_count() const { return static_cast<int>(visible_.size()); }
  const Row* current() const;
  Row* current_mut();
  void activate_current();
  bool on_main(ftxui::Event e);
  bool on_sub(ftxui::Event e);
  bool on_text(ftxui::Event e);
  bool on_capture(ftxui::Event e);
  void text_insert(const std::string& s);
  bool allow_edit(const Row* r);

  std::string title_ = "settings";
  std::string footer_;
  std::vector<Row> rows_;
  std::vector<int> visible_;
  std::vector<ftxui::Box> row_boxes_;   // one per visible row (click targets)
  std::vector<ftxui::Box> sub_boxes_;   // one per visible submenu item
  std::string filter_;
  int sel_ = 0;

  View view_ = Main;
  std::vector<Item> sub_items_;
  std::vector<int> sub_visible_;
  int sub_sel_ = 0;
  std::string sub_title_;
  Row* sub_row_ = nullptr;
  std::string text_;
  size_t cursor_ = 0;
  Row* edit_row_ = nullptr;
  Row* capture_row_ = nullptr;

  std::string note_;
  bool dirty_ = false;
  std::function<bool()> editable_;
  std::string blocked_msg_ = "busy — wait for the turn to finish";
  std::function<void()> on_close_;
  std::function<void()> on_save_;
  std::function<void()> rebuild_;
};

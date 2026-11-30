#include "settings.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>

#include "config.hpp"

using namespace ftxui;

namespace {

// Byte offset of the `glyph`-th UTF-8 code point in `s` (clamped).
size_t glyph_offset(const std::string& s, size_t glyph) {
  size_t i = 0, n = 0;
  while (i < s.size()) {
    if (n == glyph) return i;
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t step = 1;
    if ((c & 0xE0) == 0xC0) step = 2;
    else if ((c & 0xF0) == 0xE0) step = 3;
    else if ((c & 0xF8) == 0xF0) step = 4;
    i = std::min(s.size(), i + step);
    ++n;
  }
  return s.size();
}

size_t glyph_count(const std::string& s) {
  size_t n = 0;
  for (size_t i = 0; i < s.size(); ++i)
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) ++n;
  return n;
}

std::string upper(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

bool contains_ci(const std::string& hay, const std::string& needle) {
  if (needle.empty()) return true;
  auto h = upper(hay);
  auto n = upper(needle);
  // Labels use spaces; let "_" match them (and vice versa).
  for (auto& c : n)
    if (c == '_') c = ' ';
  if (h.find(n) != std::string::npos) return true;
  for (auto& c : n)
    if (c == ' ') c = '_';
  return h.find(n) != std::string::npos;
}

}  // namespace

bool SettingsPanel::allow_edit(const Row* r) {
  if (r && r->safe_while_busy) return true;
  if (editable_ && !editable_()) {
    note_ = blocked_msg_;
    return false;
  }
  return true;
}

void SettingsPanel::rebuild() {
  visible_.clear();
  for (size_t i = 0; i < rows_.size(); ++i) {
    const Row& r = rows_[i];
    if (filter_.empty() || contains_ci(r.label, filter_) ||
        contains_ci(r.section, filter_) || contains_ci(r.hint, filter_))
      visible_.push_back(static_cast<int>(i));
  }
  sel_ = std::clamp(sel_, 0, std::max(0, static_cast<int>(visible_.size()) - 1));
}

void SettingsPanel::rebuild_sub() {
  sub_visible_.clear();
  for (size_t i = 0; i < sub_items_.size(); ++i) {
    const Item& it = sub_items_[i];
    if (filter_.empty() || contains_ci(it.label, filter_) ||
        contains_ci(it.note, filter_))
      sub_visible_.push_back(static_cast<int>(i));
  }
  sub_sel_ = std::clamp(sub_sel_, 0, std::max(0, static_cast<int>(sub_visible_.size()) - 1));
}

const SettingsPanel::Row* SettingsPanel::current() const {
  if (sel_ < 0 || sel_ >= static_cast<int>(visible_.size())) return nullptr;
  return &rows_[visible_[sel_]];
}

SettingsPanel::Row* SettingsPanel::current_mut() {
  return const_cast<Row*>(const_cast<const SettingsPanel*>(this)->current());
}

void SettingsPanel::move(int delta) {
  if (visible_.empty()) return;
  sel_ = std::clamp(sel_ + delta, 0, static_cast<int>(visible_.size()) - 1);
}

void SettingsPanel::activate_current() {
  Row* r = current_mut();
  if (!r) return;
  // Opening a submenu is read-only; running its items is gated separately.
  if (r->kind != Submenu && !allow_edit(r)) return;
  switch (r->kind) {
    case Action:
      if (r->activate) r->activate();
      if (r->close_on_activate && on_close_) on_close_();
      else if (rebuild_) rebuild_();
      break;
    case Toggle:
      if (r->adjust) r->adjust(+1);
      dirty_ = true;
      if (rebuild_) rebuild_();
      break;
    case Number:
      edit_row_ = r;
      text_ = r->value ? r->value() : std::string();
      cursor_ = glyph_count(text_);
      view_ = TextInput;
      break;
    case Rebind:
      capture_row_ = r;
      view_ = CaptureKey;
      break;
    case Text:
      edit_row_ = r;
      text_ = r->initial ? r->initial() : std::string();
      cursor_ = glyph_count(text_);
      view_ = TextInput;
      break;
    case Submenu:
      sub_items_ = r->items_fn ? r->items_fn() : r->items;
      if (sub_items_.empty()) {
        note_ = r->label + ": nothing here";
        break;
      }
      sub_title_ = r->label;
      sub_row_ = r;
      sub_sel_ = 0;
      filter_.clear();  // the filter applies to one view at a time
      rebuild();
      rebuild_sub();
      view_ = SubList;
      break;
  }
}

Element SettingsPanel::Render() {
  static const Color kAccent(0x61afef_rgb);
  static const Color kOn(0x98c379_rgb);
  static const Color kOff(0xe06c75_rgb);
  static const Color kVal(0xe5c07b_rgb);
  static const Color kSection(0x56b6c2_rgb);

  Elements body;
  std::string footer;

  if (view_ == Main) {
    Elements list;
    std::string section;
    row_boxes_.assign(visible_.size(), Box{});
    if (visible_.empty()) list.push_back(text("   no match") | dim);
    for (int k = 0; k < static_cast<int>(visible_.size()); ++k) {
      const Row& r = rows_[visible_[k]];
      if (!r.section.empty() && r.section != section) {
        section = r.section;
        list.push_back(hbox({text("   "), text(upper(section)) | color(kSection)}));
      }
      bool active = (k == sel_);
      std::string val = r.value ? r.value() : std::string();
      Color vc = kVal;
      if (r.kind == Toggle) vc = (val == "on") ? kOn : kOff;

      Elements row = {text(active ? " ▸ " : "   ") | (active ? color(kAccent) : nothing),
                      text(r.label) | (active ? bold : nothing)};
      if (!r.hint.empty()) row.push_back(text("  " + r.hint) | dim);
      row.push_back(filler());
      if (!val.empty()) row.push_back(text(val) | color(vc));
      if (r.kind == Number) row.push_back(text("  ·  ") | dim);
      if (r.kind == Submenu || r.kind == Text) row.push_back(text(" ▸") | dim);
      Element e = hbox(std::move(row));
      if (active) e = e | focus;
      list.push_back(std::move(e) | reflect(row_boxes_[k]));
    }
    body.push_back(vbox(std::move(list)) | yframe | flex);
    footer = footer_.empty()
                 ? "↑/↓ move · ←/→ adjust · Enter open · type to filter · Ctrl+D save · Esc close"
                 : footer_;
  } else if (view_ == SubList) {
    Elements list;
    sub_boxes_.assign(sub_visible_.size(), Box{});
    if (sub_visible_.empty()) list.push_back(text("   no match") | dim);
    for (int k = 0; k < static_cast<int>(sub_visible_.size()); ++k) {
      const Item& it = sub_items_[sub_visible_[k]];
      bool active = (k == sub_sel_);
      Elements row = {text(active ? " ▸ " : "   ") | (active ? color(kAccent) : nothing),
                      text(it.label) | (active ? bold : nothing)};
      if (!it.note.empty()) row.push_back(text("  " + it.note) | dim);
      Element e = hbox(std::move(row));
      if (active) e = e | focus;
      list.push_back(std::move(e) | reflect(sub_boxes_[k]));
    }
    body.push_back(vbox(std::move(list)) | yframe | flex);
    footer = "↑/↓ move · Enter run · type to filter · Esc back";
  } else if (view_ == TextInput) {
    size_t off = glyph_offset(text_, cursor_);
    std::string head = text_.substr(0, off);
    size_t next = glyph_offset(text_, cursor_ + 1);
    std::string at = text_.substr(off, next - off);
    std::string tail = text_.substr(next);
    if (at.empty()) at = " ";
    body.push_back(hbox({text("  "), text(head), text(at) | inverted | color(kAccent),
                         text(tail) | flex}));
    body.push_back(text(""));
    footer = "Enter apply · Esc discard · Backspace delete · ←/→ move · Home/End";
  } else {  // CaptureKey
    body.push_back(hbox({text("  press the new shortcut… ") | bold | color(kAccent)}));
    body.push_back(text(""));
    footer = "any key binds · Backspace unbinds · Esc cancels";
  }

  body.push_back(hbox({text("  "),
                       text(note_.empty() ? footer : note_) |
                            (note_.empty() ? dim : (bold | color(0xe5c07b_rgb)))}));

  Elements out;
  std::string title = title_;
  if (view_ == SubList) title += " · " + sub_title_;
  if (view_ == TextInput) title += " · edit " + (edit_row_ ? edit_row_->label : std::string());
  if (view_ == CaptureKey) title += " · rebind key";

  Elements head = {text(" ▍ ") | bold | color(kAccent), text(title) | bold | color(kAccent), filler()};
  if (view_ == Main) head.push_back(text("filter: " + (filter_.empty() ? "—" : filter_)) | dim);
  if (dirty_) head.push_back(text("  ● unsaved") | bold | color(kVal));
  out.push_back(hbox(std::move(head)));
  out.push_back(separator());
  for (auto& b : body) out.push_back(std::move(b));

  int term = Terminal::Size().dimy;
  int termx = Terminal::Size().dimx;

  // Height fits the content (bounded), so the popup never towers over a short list.
  int content = 0;
  if (view_ == Main) {
    std::string last_section;
    for (int k = 0; k < static_cast<int>(visible_.size()); ++k) {
      const std::string& s = rows_[visible_[k]].section;
      if (!s.empty() && s != last_section) ++content;
      last_section = s;
      ++content;
    }
    if (visible_.empty()) content = 1;
  } else if (view_ == SubList) {
    content = std::max(1, static_cast<int>(sub_visible_.size()));
  } else {
    content = 3;
  }
  content += 1;  // note / footer line
  int max_h = std::max(12, term - 4);
  int height = std::clamp(content + 5, 10, max_h);

  return vbox(std::move(out)) | border | bgcolor(0x1e2227_rgb) |
         size(WIDTH, EQUAL, std::min(std::max(64, termx - 12), 92)) |
         size(HEIGHT, EQUAL, height);
}

void SettingsPanel::text_insert(const std::string& s) {
  size_t off = glyph_offset(text_, cursor_);
  text_.insert(off, s);
  cursor_++;
}

bool SettingsPanel::on_text(Event e) {
  if (e == Event::Return) {
    if (edit_row_ && edit_row_->commit) {
      if (edit_row_->kind == Number) {
        int v = std::atoi(text_.c_str());
        if (v > 0) edit_row_->commit(std::to_string(v));
      } else {
        edit_row_->commit(text_);
      }
      dirty_ = true;
    }
    edit_row_ = nullptr;
    view_ = Main;
    if (rebuild_) rebuild_();
    return true;
  }
  if (e == Event::Escape) {
    edit_row_ = nullptr;
    view_ = Main;
    return true;
  }
  if (e == Event::Backspace) {
    if (cursor_ == 0) return true;
    size_t a = glyph_offset(text_, cursor_ - 1);
    size_t b = glyph_offset(text_, cursor_);
    text_.erase(a, b - a);
    cursor_--;
    return true;
  }
  if (e == Event::Delete) {
    size_t a = glyph_offset(text_, cursor_);
    size_t b = glyph_offset(text_, cursor_ + 1);
    text_.erase(a, b - a);
    return true;
  }
  if (e == Event::ArrowLeft) {
    cursor_ = cursor_ > 0 ? cursor_ - 1 : 0;
    return true;
  }
  if (e == Event::ArrowRight) {
    if (cursor_ < glyph_count(text_)) ++cursor_;
    return true;
  }
  if (e == Event::ArrowUp || e == Event::ArrowDown) return true;
  if (e == Event::Home) {
    cursor_ = 0;
    return true;
  }
  if (e == Event::End) {
    cursor_ = glyph_count(text_);
    return true;
  }
  if (e.is_character() && !e.is_mouse()) {
    std::string c = e.character();
    if (edit_row_ && edit_row_->kind == Number) {
      bool ok = c.size() == 1 && std::isdigit(static_cast<unsigned char>(c[0]));
      if (ok && text_.size() < 4) text_insert(c);
      return true;
    }
    text_insert(c);
    return true;
  }
  return true;
}

bool SettingsPanel::on_capture(Event e) {
  Row* r = capture_row_;
  capture_row_ = nullptr;
  view_ = Main;
  if (e != Event::Escape && r) {
    int code = -1;
    if (e == Event::Backspace)
      code = 0;  // unbind
    else if (e.input().size() == 1)
      code = static_cast<unsigned char>(e.input()[0]);

    if (code < 0) {
      note_ = "unsupported key — only Ctrl+letter / Ctrl+digit can be bound";
    } else if (r->set_key && r->set_key(code)) {
      dirty_ = true;
      note_ = "bound to " + Keybinds::label(code);
      if (rebuild_) rebuild_();
    } else {
      note_ = "that key is already used by another action";
    }
  }
  return true;
}

bool SettingsPanel::on_sub(Event e) {
  int last = static_cast<int>(sub_visible_.size()) - 1;
  if (e == Event::Escape) {
    if (!filter_.empty()) {
      filter_.clear();
      rebuild_sub();
      return true;
    }
    view_ = Main;
    return true;
  }
  if (e == Event::ArrowUp) {
    sub_sel_ = std::max(0, sub_sel_ - 1);
    return true;
  }
  if (e == Event::ArrowDown) {
    sub_sel_ = std::max(0, std::min(last, sub_sel_ + 1));
    return true;
  }
  if (e == Event::Home) {
    sub_sel_ = 0;
    return true;
  }
  if (e == Event::End) {
    sub_sel_ = std::max(0, last);
    return true;
  }
  if (e == Event::Return) {
    if (sub_sel_ >= 0 && sub_sel_ <= last) {
      if (!allow_edit(sub_row_)) return true;
      auto fn = sub_items_[sub_visible_[sub_sel_]].run;
      view_ = Main;
      if (fn) fn();
      dirty_ = true;
      if (rebuild_) rebuild_();
    }
    return true;
  }
  if (e == Event::Backspace) {
    if (!filter_.empty()) {
      filter_.pop_back();
      rebuild_sub();
    }
    return true;
  }
  if (e.is_mouse()) {
    if (e.mouse().button == Mouse::Left && e.mouse().motion == Mouse::Pressed) {
      for (size_t k = 0; k < sub_boxes_.size(); ++k)
        if (sub_boxes_[k].Contain(e.mouse().x, e.mouse().y)) {
          sub_sel_ = static_cast<int>(k);
          if (allow_edit(sub_row_)) {
            auto fn = sub_items_[sub_visible_[sub_sel_]].run;
            view_ = Main;
            if (fn) fn();
            dirty_ = true;
            if (rebuild_) rebuild_();
          }
          return true;
        }
      return true;
    }
    if (e.mouse().button == Mouse::WheelUp) sub_sel_ = std::max(0, sub_sel_ - 1);
    if (e.mouse().button == Mouse::WheelDown) sub_sel_ = std::min(last, sub_sel_ + 1);
    return true;
  }
  if (e.is_character()) {
    std::string c = e.character();
    if (!c.empty() && c[0] == '/') {
      filter_.clear();
      c.erase(0, 1);
    }
    bool ok = !c.empty() && (std::isalnum(static_cast<unsigned char>(c[0])) ||
                             c[0] == '_' || c[0] == ' ');
    if (ok) {
      filter_ += c;
      rebuild_sub();
    }
    return true;
  }
  return true;
}

bool SettingsPanel::on_main(Event e) {
  if (e == Event::Escape) {
    if (!filter_.empty()) {
      filter_.clear();
      rebuild();
      return true;
    }
    if (on_close_) on_close_();
    return true;
  }
  if (e == Event::Character('\x04')) {  // Ctrl+D save
    if (on_save_) on_save_();
    return true;
  }
  if (e == Event::ArrowUp) {
    move(-1);
    return true;
  }
  if (e == Event::ArrowDown) {
    move(+1);
    return true;
  }
  if (e == Event::Home) {
    sel_ = 0;
    return true;
  }
  if (e == Event::End) {
    sel_ = visible_.empty() ? 0 : static_cast<int>(visible_.size()) - 1;
    return true;
  }
  Row* r = current_mut();
  if (e == Event::ArrowLeft) {
    if (r && r->adjust && allow_edit(r)) {
      r->adjust(-1);
      dirty_ = true;
      if (rebuild_) rebuild_();
    }
    return true;
  }
  if (e == Event::ArrowRight) {
    if (r && r->adjust && allow_edit(r)) {
      r->adjust(+1);
      dirty_ = true;
      if (rebuild_) rebuild_();
    }
    return true;
  }
  if (e == Event::Return || e == Event::Character('\t')) {
    activate_current();
    return true;
  }
  if (e == Event::Backspace) {
    if (!filter_.empty()) {
      filter_.pop_back();
      rebuild();
    }
    return true;
  }
  if (e.is_mouse()) {
    // Click a row to select it; click the selected row to activate.
    if (e.mouse().button == Mouse::Left && e.mouse().motion == Mouse::Pressed) {
      for (size_t k = 0; k < row_boxes_.size(); ++k)
        if (row_boxes_[k].Contain(e.mouse().x, e.mouse().y)) {
          int old = sel_;
          sel_ = static_cast<int>(k);
          if (sel_ != old) return true;
          activate_current();
          return true;
        }
      return true;
    }
    if (e.mouse().button == Mouse::WheelUp) move(-1);
    if (e.mouse().button == Mouse::WheelDown) move(+1);
    return true;
  }
  if (e.is_character()) {
    std::string c = e.character();
    if (!c.empty() && c[0] == '/') {
      filter_.clear();
      c.erase(0, 1);
    }
    bool ok = !c.empty() && (std::isalnum(static_cast<unsigned char>(c[0])) ||
                             c[0] == '_' || c[0] == ' ');
    if (ok) {
      if (filter_.empty() && (c[0] == ' ')) return true;
      filter_ += c;
      rebuild();
    }
    return true;
  }
  return true;
}

bool SettingsPanel::OnEvent(Event e) {
  // Redraw ticks (the stream ticker posts Custom events) must not erase the
  // feedback note from the user's last action.
  if (e != Event::Custom) note_.clear();
  if (e == Event::Character('\x04')) {  // Ctrl+D (Ctrl+S is swallowed by IXON)
    if (on_save_) on_save_();
    return true;
  }
  switch (view_) {
    case Main:
      return on_main(e);
    case SubList:
      return on_sub(e);
    case TextInput:
      return on_text(e);
    case CaptureKey:
      return on_capture(e);
  }
  return true;
}

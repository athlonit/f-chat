#include "md.hpp"

#include <cctype>
#include <ftxui/dom/elements.hpp>
#include <string>
#include <vector>

using namespace ftxui;

namespace {

const Color kHeading{0x61afef_rgb};
const Color kHeading3{0x56b6c2_rgb};
const Color kBullet{0xe5c07b_rgb};
const Color kCodeFg{0xe06c75_rgb};
const Color kCodeBg{0x3b4048_rgb};
const Color kBlockBg{0x23272e_rgb};
const Color kLink{0x56b6c2_rgb};
const Color kQuote{0x7f848e_rgb};

struct Run {
  std::string text;
  bool bold = false;
  bool faint = false;  // italic (v5 has no italic decorator) + dim url suffixes
  bool code = false;
  bool strike = false;
  bool link = false;
};

Element style_word(const std::string& word, const Run& r) {
  Element e = text(word);
  if (r.code) return e | color(kCodeFg) | bgcolor(kCodeBg);
  if (r.link) e = e | color(kLink) | underlined;
  if (r.bold) e = e | bold;
  if (r.faint) e = e | dim;
  if (r.strike) e = e | strikethrough;
  return e;
}

std::vector<Run> parse_inline(const std::string& s) {
  std::vector<Run> runs;
  std::string plain;
  auto flush = [&] {
    if (!plain.empty()) {
      runs.push_back({plain});
      plain.clear();
    }
  };
  size_t i = 0, n = s.size();
  while (i < n) {
    char c = s[i];
    if (c == '\\' && i + 1 < n && std::ispunct((unsigned char)s[i + 1])) {
      plain += s[i + 1];
      i += 2;
      continue;
    }
    if (c == '`') {
      auto e = s.find('`', i + 1);
      if (e != std::string::npos) {
        flush();
        Run r;
        r.text = s.substr(i + 1, e - i - 1);
        r.code = true;
        if (!r.text.empty()) runs.push_back(r);
        i = e + 1;
        continue;
      }
    }
    if ((c == '*' || c == '_') && i + 1 < n && s[i + 1] == c) {
      std::string m(2, c);
      auto e = s.find(m, i + 2);
      if (e != std::string::npos) {
        flush();
        Run r;
        r.text = s.substr(i + 2, e - i - 2);
        r.bold = true;
        runs.push_back(r);
        i = e + 2;
        continue;
      }
    }
    if (c == '~' && i + 1 < n && s[i + 1] == '~') {
      auto e = s.find("~~", i + 2);
      if (e != std::string::npos) {
        flush();
        Run r;
        r.text = s.substr(i + 2, e - i - 2);
        r.strike = true;
        runs.push_back(r);
        i = e + 2;
        continue;
      }
    }
    if (c == '*') {
      auto e = s.find('*', i + 1);
      if (e != std::string::npos && e > i + 1) {
        flush();
        Run r;
        r.text = s.substr(i + 1, e - i - 1);
        r.faint = true;
        runs.push_back(r);
        i = e + 1;
        continue;
      }
    }
    if (c == '_' && (i == 0 || !std::isalnum((unsigned char)s[i - 1]))) {
      auto e = s.find('_', i + 1);
      if (e != std::string::npos && e > i + 1 &&
          (e + 1 >= n || !std::isalnum((unsigned char)s[e + 1]))) {
        flush();
        Run r;
        r.text = s.substr(i + 1, e - i - 1);
        r.faint = true;
        runs.push_back(r);
        i = e + 1;
        continue;
      }
    }
    if (c == '[') {
      auto cb = s.find(']', i + 1);
      if (cb != std::string::npos && cb + 1 < n && s[cb + 1] == '(') {
        auto cp = s.find(')', cb + 2);
        if (cp != std::string::npos) {
          flush();
          Run lab;
          lab.text = s.substr(i + 1, cb - i - 1);
          lab.link = true;
          if (!lab.text.empty()) runs.push_back(lab);
          std::string url = s.substr(cb + 2, cp - cb - 2);
          if (!url.empty() && url != lab.text) {
            Run u;
            u.text = " (" + url + ")";
            u.faint = true;
            runs.push_back(u);
          }
          i = cp + 1;
          continue;
        }
      }
    }
    plain += c;
    ++i;
  }
  flush();
  return runs;
}

// Inline markdown as word-wrapping styled tokens.
Element inline_element(const std::string& s) {
  Elements toks;
  for (auto& r : parse_inline(s)) {
    std::string word;
    for (char c : r.text) {
      if (c == ' ') {
        if (!word.empty()) {
          toks.push_back(style_word(word, r));
          word.clear();
        }
        toks.push_back(text(" "));
      } else {
        word += c;
      }
    }
    if (!word.empty()) toks.push_back(style_word(word, r));
  }
  if (toks.empty()) return text("");
  return hflow(toks);
}

std::vector<std::string> split_lines(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == '\n') {
      if (!cur.empty() && cur.back() == '\r') cur.pop_back();
      out.push_back(cur);
      cur.clear();
    } else if (c != '\r') {
      cur += c;
    }
  }
  out.push_back(cur);
  return out;
}

std::string ltrim(const std::string& s) {
  size_t p = s.find_first_not_of(" \t");
  return p == std::string::npos ? std::string() : s.substr(p);
}

bool is_hr(const std::string& t) {
  if (t.size() < 3) return false;
  char c = t[0];
  if (c != '-' && c != '*' && c != '_') return false;
  for (char x : t)
    if (x != c && x != ' ') return false;
  return true;
}

bool is_heading(const std::string& t) {
  return !t.empty() && t[0] == '#';
}

bool is_fence(const std::string& t) {
  return t.rfind("```", 0) == 0 || t.rfind("~~~", 0) == 0;
}

bool is_quote(const std::string& t) { return t.rfind("> ", 0) == 0 || t == ">"; }

bool match_list(const std::string& line, int* indent_out = nullptr,
                std::string* marker_out = nullptr,
                std::string* body_out = nullptr) {
  size_t i = 0, n = line.size();
  while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
  size_t ws = i;
  if (i >= n) return false;
  size_t m_start = i;
  if (line[i] == '-' || line[i] == '*' || line[i] == '+') {
    ++i;
  } else if (std::isdigit((unsigned char)line[i])) {
    while (i < n && std::isdigit((unsigned char)line[i])) ++i;
    if (i >= n || (line[i] != '.' && line[i] != ')')) return false;
    ++i;
  } else {
    return false;
  }
  size_t m_end = i;
  if (i >= n || (line[i] != ' ' && line[i] != '\t')) return false;
  while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
  if (indent_out) *indent_out = std::min(4, (int)ws / 2);
  if (marker_out) *marker_out = line.substr(m_start, m_end - m_start);
  if (body_out) *body_out = line.substr(i);
  return true;
}

bool is_block_start(const std::string& t) {
  return t.empty() || is_hr(t) || is_heading(t) || is_fence(t) || is_quote(t) ||
         match_list(t);
}

}  // namespace

Element render_markdown(const std::string& md) {
  if (md.empty()) return text("");
  auto lines = split_lines(md);
  Elements out;
  size_t i = 0;
  while (i < lines.size()) {
    std::string t = ltrim(lines[i]);
    if (t.empty()) {
      out.push_back(text(""));
      ++i;
      continue;
    }
    if (is_fence(t)) {
      std::string fence = t.substr(0, 3);
      Elements code;
      ++i;
      while (i < lines.size() && ltrim(lines[i]).rfind(fence, 0) != 0) {
        code.push_back(text("  " + (lines[i].empty() ? std::string(" ") : lines[i])));
        ++i;
      }
      if (i < lines.size()) ++i;  // closing fence
      out.push_back(vbox(code) | bgcolor(kBlockBg) | flex);
      continue;
    }
    if (is_hr(t)) {
      out.push_back(dim(separator()));
      ++i;
      continue;
    }
    if (is_heading(t)) {
      int lvl = 0;
      while (lvl < (int)t.size() && t[lvl] == '#') ++lvl;
      std::string content =
          lvl < 6 && t.size() > (size_t)lvl + 1 && t[lvl] == ' '
              ? t.substr(lvl + 1)
              : t;
      if (lvl <= 2) out.push_back(text(""));
      Color bar = lvl <= 2 ? kHeading : kHeading3;
      Element row = hbox({text("▍ ") | color(bar) | bold,
                          inline_element(content) | flex});
      out.push_back(row | bold);
      ++i;
      continue;
    }
    if (is_quote(t)) {
      Elements q;
      while (i < lines.size()) {
        std::string s = ltrim(lines[i]);
        if (!is_quote(s)) break;
        std::string body = s.size() > 2 ? s.substr(2) : std::string();
        q.push_back(inline_element(body) | dim);
        ++i;
      }
      out.push_back(hbox({text("│ ") | color(kQuote), vbox(q) | flex}));
      continue;
    }
    int indent = 0;
    std::string marker, body;
    if (match_list(lines[i], &indent, &marker, &body)) {
      std::string glyph = std::isdigit((unsigned char)marker[0])
                              ? marker + " "
                              : (indent > 0 ? "◦ " : "• ");
      out.push_back(hbox({text(std::string(indent * 2, ' ')),
                          text(glyph) | color(kBullet),
                          inline_element(body) | flex}));
      ++i;
      continue;
    }
    // paragraph: merge consecutive plain lines
    std::string para;
    while (i < lines.size()) {
      std::string s = ltrim(lines[i]);
      if (is_block_start(s)) break;
      if (!para.empty()) para += " ";
      para += s;
      ++i;
    }
    out.push_back(inline_element(para));
  }
  return vbox(out);
}

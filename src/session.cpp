#include "session.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <sstream>

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::string now_iso() {
  auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tm{};
  localtime_r(&t, &tm);
  std::ostringstream os;
  os << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
  return os.str();
}

std::string new_session_id() {
  auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tm{};
  localtime_r(&t, &tm);
  std::ostringstream os;
  os << std::put_time(&tm, "%Y%m%d-%H%M%S");
  return os.str();
}

std::string sanitize_id(const std::string& raw) {
  std::string out;
  for (char c : raw) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
      out += c;
  }
  return out.empty() ? new_session_id() : out;
}

std::string first_user_preview(const std::vector<ChatMessage>& history) {
  for (auto& m : history) {
    if (m.role == "user" && !m.content.empty()) {
      std::string s = m.content;
      for (char& c : s)
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
      if (s.size() > 56) s = s.substr(0, 53) + "...";
      return s;
    }
  }
  return "(empty)";
}

}  // namespace

std::string sessions_dir() {
  const char* xdg = std::getenv("XDG_DATA_HOME");
  std::string base = (xdg && *xdg)
                         ? std::string(xdg)
                         : (std::string(std::getenv("HOME") ? std::getenv("HOME") : ".") +
                            "/.local/share");
  return base + "/f-chat/sessions";
}

std::string save_session(const std::string& id, const std::string& cwd,
                         const std::string& model,
                         const std::vector<ChatMessage>& history) {
  std::string sid = id.empty() ? new_session_id() : sanitize_id(id);
  std::error_code ec;
  fs::create_directories(sessions_dir(), ec);

  json msgs = json::array();
  for (auto& m : history) {
    json jm{{"role", m.role}, {"content", m.content}};
    if (!m.tool_call_id.empty()) jm["tool_call_id"] = m.tool_call_id;
    if (!m.tool_calls.empty()) {
      json tcs = json::array();
      for (auto& tc : m.tool_calls)
        tcs.push_back({{"id", tc.id}, {"name", tc.name}, {"arguments", tc.arguments}});
      jm["tool_calls"] = tcs;
    }
    msgs.push_back(std::move(jm));
  }

  json doc{
      {"id", sid},
      {"cwd", cwd},
      {"model", model},
      {"updated", now_iso()},
      {"preview", first_user_preview(history)},
      {"messages", std::move(msgs)},
  };

  // Replace invalid UTF-8 (tool output, @file, cut streams) instead of
  // throwing: a throw here after the file was opened with trunc would wipe
  // the last good session.
  std::string text =
      doc.dump(2, ' ', false, json::error_handler_t::replace);
  // Atomic write: temp file + rename, so a kill/crash mid-save cannot
  // corrupt the existing session.
  std::string path = sessions_dir() + "/" + sid + ".json";
  std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return sid;
    f << text;
  }
  fs::rename(tmp, path, ec);
  if (ec) fs::remove(tmp, ec);
  return sid;
}

bool load_session(const std::string& id, std::vector<ChatMessage>& history,
                  std::string* model_out) {
  std::ifstream f(sessions_dir() + "/" + sanitize_id(id) + ".json");
  if (!f) return false;
  try {
    json doc = json::parse(f);
    if (model_out && doc.contains("model") && doc["model"].is_string())
      *model_out = doc["model"].get<std::string>();
    history.clear();
    for (auto& jm : doc.value("messages", json::array())) {
      ChatMessage m;
      m.role = jm.value("role", "");
      m.content = jm.value("content", "");
      m.tool_call_id = jm.value("tool_call_id", "");
      if (jm.contains("tool_calls") && jm["tool_calls"].is_array()) {
        for (auto& tc : jm["tool_calls"]) {
          m.tool_calls.push_back(
              {tc.value("id", ""), tc.value("name", ""), tc.value("arguments", "")});
        }
      }
      history.push_back(std::move(m));
    }
    return true;
  } catch (...) {
    return false;
  }
}

std::vector<SessionMeta> list_sessions(const std::string& filter_cwd) {
  std::vector<SessionMeta> out;
  std::error_code ec;
  if (!fs::exists(sessions_dir(), ec)) return out;
  for (auto& entry : fs::directory_iterator(sessions_dir(), ec)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
    std::ifstream f(entry.path());
    if (!f) continue;
    try {
      json doc = json::parse(f);
      SessionMeta meta{
          doc.value("id", entry.path().stem().string()),
          doc.value("cwd", ""),
          doc.value("model", ""),
          doc.value("updated", ""),
          doc.value("preview", ""),
      };
      if (!filter_cwd.empty() && meta.cwd != filter_cwd) continue;
      out.push_back(std::move(meta));
    } catch (...) {
    }
  }
  std::sort(out.begin(), out.end(),
            [](const SessionMeta& a, const SessionMeta& b) {
              return a.updated > b.updated;
            });
  return out;
}

std::string latest_session_for_cwd(const std::string& cwd) {
  auto list = list_sessions(cwd);
  return list.empty() ? "" : list.front().id;
}

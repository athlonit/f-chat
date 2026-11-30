#pragma once
#include <string>
#include <vector>

#include "api.hpp"

struct SessionMeta {
  std::string id;
  std::string cwd;
  std::string model;
  std::string updated;
  std::string preview;
};

std::string sessions_dir();

// Save session to disk. If `id` is empty, generates a timestamp ID. Returns the ID.
std::string save_session(const std::string& id, const std::string& cwd,
                         const std::string& model,
                         const std::vector<ChatMessage>& history);

// Load session by ID. Returns false if missing or unreadable.
bool load_session(const std::string& id, std::vector<ChatMessage>& history,
                  std::string* model_out = nullptr);

// List sessions newest-first. If filter_cwd is non-empty, only matching cwd.
std::vector<SessionMeta> list_sessions(const std::string& filter_cwd = "");

// Return the most recently updated session ID for `cwd`, or empty if none.
std::string latest_session_for_cwd(const std::string& cwd);

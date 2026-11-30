#pragma once
#include <string>
#include <vector>

#include "config.hpp"
#include "http.hpp"

struct SearchResult {
  std::string title;
  std::string url;
  std::string snippet;
};

// Runs the configured search backends (Tavily if a key is set, then DuckDuckGo
// Lite, then Wikipedia) and returns the first non-empty result set.
std::vector<SearchResult> web_search(const std::string& query, const Config& cfg,
                                     const CancelToken& cancel,
                                     std::string* backend = nullptr);

// Human/model-readable rendering of results for the tool message.
std::string format_results(const std::string& query,
                           const std::vector<SearchResult>& results,
                           const std::string& backend);

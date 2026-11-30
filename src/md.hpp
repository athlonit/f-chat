#pragma once
#include <ftxui/dom/elements.hpp>

// Render a markdown-lite string into a wrapped, styled FTXUI element.
// Supported: headings, fenced code blocks, inline code, bold, italic,
// strikethrough, bullet/numbered lists, blockquotes, horizontal rules,
// [label](url) links. Everything else renders as plain text.
ftxui::Element render_markdown(const std::string& text);

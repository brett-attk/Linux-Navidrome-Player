#include "lyrics/lyricsfile.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

namespace radio::lyrics {
namespace {

struct RawLine {
  int indent = 0;
  std::string content;
};

std::string trim_copy(std::string_view v) {
  while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) {
    v.remove_prefix(1);
  }
  while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) {
    v.remove_suffix(1);
  }
  return std::string(v);
}

std::string unquote(std::string_view v) {
  std::string s = trim_copy(v);
  if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
    s = s.substr(1, s.size() - 2);
    // YAML single-quoted escapes: '' → '
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '\'' && i + 1 < s.size() && s[i + 1] == '\'') {
        out.push_back('\'');
        ++i;
      } else {
        out.push_back(s[i]);
      }
    }
    return out;
  }
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

bool parse_bool(std::string_view v, bool& out) {
  const std::string s = unquote(v);
  if (s == "true" || s == "True" || s == "TRUE") {
    out = true;
    return true;
  }
  if (s == "false" || s == "False" || s == "FALSE") {
    out = false;
    return true;
  }
  return false;
}

bool parse_int(std::string_view v, std::int32_t& out) {
  const std::string s = unquote(v);
  if (s.empty()) {
    return false;
  }
  char* end = nullptr;
  const long n = std::strtol(s.c_str(), &end, 10);
  if (end == s.c_str()) {
    return false;
  }
  out = static_cast<std::int32_t>(n);
  return true;
}

std::vector<RawLine> split_lines(std::string_view yaml) {
  std::vector<RawLine> out;
  std::size_t i = 0;
  while (i < yaml.size()) {
    std::size_t end = yaml.find('\n', i);
    if (end == std::string_view::npos) {
      end = yaml.size();
    }
    std::string_view raw = yaml.substr(i, end - i);
    i = end + 1;
    if (!raw.empty() && raw.back() == '\r') {
      raw.remove_suffix(1);
    }
    int indent = 0;
    while (indent < static_cast<int>(raw.size()) &&
           raw[static_cast<std::size_t>(indent)] == ' ') {
      ++indent;
    }
    std::string_view content = raw.substr(static_cast<std::size_t>(indent));
    if (content.empty() || content.front() == '#') {
      continue;
    }
    out.push_back(RawLine{indent, std::string(content)});
  }
  return out;
}

bool split_kv(std::string_view content, std::string& key, std::string& value) {
  const auto colon = content.find(':');
  if (colon == std::string_view::npos || colon == 0) {
    return false;
  }
  key = trim_copy(content.substr(0, colon));
  value = trim_copy(content.substr(colon + 1));
  return !key.empty();
}

std::string read_block(const std::vector<RawLine>& lines, std::size_t& idx,
                       int parent_indent) {
  std::string out;
  ++idx;
  while (idx < lines.size() && lines[idx].indent > parent_indent) {
    if (!out.empty()) {
      out.push_back('\n');
    }
    const int extra = std::max(0, lines[idx].indent - (parent_indent + 2));
    out.append(static_cast<std::size_t>(extra), ' ');
    out.append(lines[idx].content);
    ++idx;
  }
  return out;
}

void apply_offset(std::vector<LyricLine>& lines, std::int32_t offset_ms) {
  if (offset_ms == 0) {
    return;
  }
  const std::int64_t delta = static_cast<std::int64_t>(offset_ms) * 1'000'000LL;
  for (auto& line : lines) {
    line.offset_ns = std::max<std::int64_t>(0, line.offset_ns + delta);
    if (line.end_ns >= 0) {
      line.end_ns = std::max<std::int64_t>(0, line.end_ns + delta);
    }
    for (auto& w : line.words) {
      w.offset_ns = std::max<std::int64_t>(0, w.offset_ns + delta);
      if (w.end_ns >= 0) {
        w.end_ns = std::max<std::int64_t>(0, w.end_ns + delta);
      }
    }
  }
}

void apply_inline_fields(LyricLine& line, const std::string& key,
                         const std::string& value) {
  if (key == "text") {
    line.text = unquote(value);
  } else if (key == "start_ms") {
    std::int32_t ms = 0;
    if (parse_int(value, ms)) {
      line.offset_ns = static_cast<std::int64_t>(ms) * 1'000'000LL;
    }
  } else if (key == "end_ms") {
    std::int32_t ms = 0;
    if (parse_int(value, ms)) {
      line.end_ns = static_cast<std::int64_t>(ms) * 1'000'000LL;
    }
  }
}

void apply_inline_fields(LyricWord& word, const std::string& key,
                         const std::string& value) {
  if (key == "text") {
    word.text = unquote(value);
  } else if (key == "start_ms") {
    std::int32_t ms = 0;
    if (parse_int(value, ms)) {
      word.offset_ns = static_cast<std::int64_t>(ms) * 1'000'000LL;
    }
  } else if (key == "end_ms") {
    std::int32_t ms = 0;
    if (parse_int(value, ms)) {
      word.end_ns = static_cast<std::int64_t>(ms) * 1'000'000LL;
    }
  }
}

}  // namespace

ParsedLyricsfile parse_lyricsfile(std::string_view yaml) {
  ParsedLyricsfile out;
  if (yaml.empty()) {
    out.error = "empty";
    return out;
  }

  const auto lines = split_lines(yaml);
  LyricLine current_line;
  LyricWord current_word;
  bool in_metadata = false;
  bool in_lines = false;
  bool in_line = false;
  bool in_words = false;
  bool have_line = false;
  bool have_word = false;
  int line_item_indent = 0;

  auto flush_word = [&] {
    if (have_word) {
      current_line.words.push_back(std::move(current_word));
      current_word = {};
      have_word = false;
    }
  };
  auto flush_line = [&] {
    flush_word();
    if (have_line) {
      out.lines.push_back(std::move(current_line));
      current_line = {};
      have_line = false;
    }
    in_line = false;
    in_words = false;
  };

  for (std::size_t i = 0; i < lines.size();) {
    const RawLine& ln = lines[i];
    const int indent = ln.indent;

    if (in_metadata && indent < 2 &&
        (ln.content.empty() || ln.content[0] != '-')) {
      in_metadata = false;
    }
    if (in_lines && indent == 0 && ln.content.rfind('-', 0) != 0 &&
        ln.content.find(':') != std::string::npos) {
      // Top-level key after lines section (e.g. plain:).
      flush_line();
      in_lines = false;
    }

    // YAML list item.
    if (!ln.content.empty() && ln.content[0] == '-') {
      std::string rest = trim_copy(ln.content.substr(1));
      std::string key;
      std::string value;
      const bool has_kv = !rest.empty() && split_kv(rest, key, value);

      // LRCLIB puts word list items at the same indent as line fields (usually
      // 2), while line items themselves are at indent 0. Spec examples indent
      // line items at 2 and words deeper. Treat as a word when we're inside
      // words: and this dash is deeper than the current line item.
      const bool word_item =
          in_words && in_line && indent > line_item_indent;

      if (word_item) {
        flush_word();
        have_word = true;
        if (has_kv) {
          apply_inline_fields(current_word, key, value);
        }
        ++i;
        continue;
      }

      if (in_lines || in_line) {
        flush_line();
        in_lines = true;
        in_line = true;
        have_line = true;
        line_item_indent = indent;
        if (has_kv) {
          apply_inline_fields(current_line, key, value);
        }
        ++i;
        continue;
      }

      ++i;
      continue;
    }

    std::string key;
    std::string value;
    if (!split_kv(ln.content, key, value)) {
      ++i;
      continue;
    }

    if (indent == 0) {
      flush_line();
      in_metadata = false;
      in_lines = false;
      if (key == "version") {
        out.version = unquote(value);
      } else if (key == "metadata") {
        in_metadata = true;
      } else if (key == "lines") {
        in_lines = true;
      } else if (key == "plain") {
        if (value == "|" || value == ">" || value.empty()) {
          out.plain = read_block(lines, i, indent);
          continue;
        }
        out.plain = unquote(value);
      }
      ++i;
      continue;
    }

    if (in_metadata && indent >= 2) {
      if (key == "title") {
        out.title = unquote(value);
      } else if (key == "artist") {
        out.artist = unquote(value);
      } else if (key == "album") {
        out.album = unquote(value);
      } else if (key == "language") {
        out.language = unquote(value);
      } else if (key == "offset_ms") {
        parse_int(value, out.offset_ms);
      } else if (key == "duration_ms") {
        parse_int(value, out.duration_ms);
      } else if (key == "instrumental") {
        parse_bool(value, out.instrumental);
      }
      ++i;
      continue;
    }

    if (have_word && indent > line_item_indent + 2) {
      apply_inline_fields(current_word, key, value);
      ++i;
      continue;
    }

    if (in_line && indent > line_item_indent) {
      if (key == "text") {
        current_line.text = unquote(value);
      } else if (key == "start_ms") {
        std::int32_t ms = 0;
        if (parse_int(value, ms)) {
          current_line.offset_ns = static_cast<std::int64_t>(ms) * 1'000'000LL;
        }
      } else if (key == "end_ms") {
        std::int32_t ms = 0;
        if (parse_int(value, ms)) {
          current_line.end_ns = static_cast<std::int64_t>(ms) * 1'000'000LL;
        }
      } else if (key == "words") {
        in_words = true;
      }
      ++i;
      continue;
    }

    ++i;
  }

  flush_line();

  if (out.instrumental) {
    out.ok = true;
    out.lines.clear();
    out.plain.clear();
    return out;
  }

  apply_offset(out.lines, out.offset_ms);
  out.ok = !out.lines.empty() || !out.plain.empty();
  if (!out.ok) {
    out.error = "no lines or plain text";
  }
  return out;
}

}  // namespace radio::lyrics

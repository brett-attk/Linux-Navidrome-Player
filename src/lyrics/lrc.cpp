#include "lyrics/lrc.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>

namespace radio::lyrics {
namespace {

bool all_digits(std::string_view s) {
  if (s.empty()) {
    return false;
  }
  for (char c : s) {
    if (!std::isdigit(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  return true;
}

bool parse_timestamp(std::string_view token, std::int64_t& out_ns) {
  // Expects mm:ss.xx or mm:ss.xxx (no surrounding brackets). Integer math only.
  if (token.size() < 4) {
    return false;
  }
  const auto colon = token.find(':');
  if (colon == std::string_view::npos || colon == 0) {
    return false;
  }
  const auto mins_sv = token.substr(0, colon);
  const auto rest = token.substr(colon + 1);
  const auto dot = rest.find('.');
  const auto secs_sv = dot == std::string_view::npos ? rest : rest.substr(0, dot);
  const auto frac_sv =
      dot == std::string_view::npos ? std::string_view{} : rest.substr(dot + 1);
  if (!all_digits(mins_sv) || !all_digits(secs_sv)) {
    return false;
  }
  if (!frac_sv.empty() && !all_digits(frac_sv)) {
    return false;
  }
  const long minutes = std::strtol(std::string(mins_sv).c_str(), nullptr, 10);
  const long seconds = std::strtol(std::string(secs_sv).c_str(), nullptr, 10);
  if (minutes < 0 || seconds < 0 || seconds >= 60) {
    return false;
  }
  std::int64_t frac_ns = 0;
  if (!frac_sv.empty()) {
    std::string frac(frac_sv);
    if (frac.size() > 9) {
      frac.resize(9);
    }
    while (frac.size() < 9) {
      frac.push_back('0');
    }
    frac_ns = std::strtoll(frac.c_str(), nullptr, 10);
  }
  out_ns = static_cast<std::int64_t>(minutes) * 60'000'000'000LL +
           static_cast<std::int64_t>(seconds) * 1'000'000'000LL + frac_ns;
  return true;
}

bool iequals_prefix(std::string_view inner, std::string_view key) {
  if (inner.size() < key.size()) {
    return false;
  }
  for (std::size_t i = 0; i < key.size(); ++i) {
    const char a =
        static_cast<char>(std::tolower(static_cast<unsigned char>(inner[i])));
    if (a != key[i]) {
      return false;
    }
  }
  return true;
}

bool parse_offset_tag(std::string_view inner, std::int32_t& out_ms) {
  constexpr std::string_view kPrefix = "offset:";
  if (!iequals_prefix(inner, kPrefix)) {
    return false;
  }
  std::string_view value = inner.substr(kPrefix.size());
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.front()))) {
    value.remove_prefix(1);
  }
  if (value.empty()) {
    return false;
  }
  char* end = nullptr;
  const std::string value_str(value);
  const long parsed = std::strtol(value_str.c_str(), &end, 10);
  if (end == value_str.c_str()) {
    return false;
  }
  out_ms = static_cast<std::int32_t>(parsed);
  return true;
}

bool parse_meta_tag(std::string_view inner, LrcMetadata& meta) {
  auto take = [&](std::string_view key, std::string& dest) {
    if (!iequals_prefix(inner, key)) {
      return false;
    }
    dest = std::string(inner.substr(key.size()));
    while (!dest.empty() &&
           std::isspace(static_cast<unsigned char>(dest.front()))) {
      dest.erase(dest.begin());
    }
    return true;
  };
  if (parse_offset_tag(inner, meta.offset_ms)) {
    return true;
  }
  return take("ar:", meta.artist) || take("ti:", meta.title) ||
         take("al:", meta.album) || take("by:", meta.author) ||
         take("length:", meta.length);
}

void parse_enhanced_words(std::string_view body, LyricLine& line) {
  // Enhanced LRC: "prefix <mm:ss.xx>word <mm:ss.xx>word2"
  std::size_t pos = 0;
  std::string plain;
  while (pos < body.size()) {
    const auto open = body.find('<', pos);
    if (open == std::string_view::npos) {
      plain.append(body.substr(pos));
      break;
    }
    const auto close = body.find('>', open + 1);
    if (close == std::string_view::npos) {
      plain.append(body.substr(pos));
      break;
    }
    plain.append(body.substr(pos, open - pos));
    const auto inner = body.substr(open + 1, close - open - 1);
    std::int64_t stamp_ns = 0;
    if (!parse_timestamp(inner, stamp_ns)) {
      plain.push_back('<');
      plain.append(inner);
      plain.push_back('>');
      pos = close + 1;
      continue;
    }
    std::size_t word_end = close + 1;
    while (word_end < body.size() && body[word_end] != '<') {
      ++word_end;
    }
    LyricWord word;
    word.offset_ns = stamp_ns;
    word.text = std::string(body.substr(close + 1, word_end - (close + 1)));
    plain.append(word.text);
    line.words.push_back(std::move(word));
    pos = word_end;
  }
  if (!line.words.empty()) {
    for (std::size_t i = 0; i + 1 < line.words.size(); ++i) {
      line.words[i].end_ns = line.words[i + 1].offset_ns;
    }
    line.text = plain;
  }
}

}  // namespace

ParsedLrc parse_lrc_with_offset(std::string_view lrc) {
  ParsedLrc out;
  std::size_t i = 0;
  while (i < lrc.size()) {
    std::size_t end = lrc.find('\n', i);
    if (end == std::string_view::npos) {
      end = lrc.size();
    }
    std::string_view raw = lrc.substr(i, end - i);
    i = end + 1;
    if (!raw.empty() && raw.back() == '\r') {
      raw.remove_suffix(1);
    }
    if (raw.empty()) {
      continue;
    }

    std::vector<std::int64_t> stamps;
    std::size_t pos = 0;
    while (pos < raw.size() && raw[pos] == '[') {
      const auto close = raw.find(']', pos + 1);
      if (close == std::string_view::npos) {
        break;
      }
      const auto inner = raw.substr(pos + 1, close - pos - 1);
      std::int64_t ns = 0;
      if (parse_timestamp(inner, ns)) {
        stamps.push_back(ns);
        pos = close + 1;
        continue;
      }
      parse_meta_tag(inner, out.meta);
      stamps.clear();
      break;
    }
    if (stamps.empty()) {
      continue;
    }
    while (pos < raw.size() &&
           std::isspace(static_cast<unsigned char>(raw[pos]))) {
      ++pos;
    }
    const std::string_view body = raw.substr(pos);
    for (std::int64_t ns : stamps) {
      LyricLine line;
      line.offset_ns = ns;
      parse_enhanced_words(body, line);
      if (line.words.empty()) {
        line.text = std::string(body);
      }
      out.lines.push_back(std::move(line));
    }
  }

  if (out.meta.offset_ms != 0) {
    const std::int64_t delta_ns =
        static_cast<std::int64_t>(out.meta.offset_ms) * 1'000'000LL;
    for (auto& line : out.lines) {
      line.offset_ns = std::max<std::int64_t>(0, line.offset_ns + delta_ns);
      if (line.end_ns >= 0) {
        line.end_ns = std::max<std::int64_t>(0, line.end_ns + delta_ns);
      }
      for (auto& word : line.words) {
        word.offset_ns = std::max<std::int64_t>(0, word.offset_ns + delta_ns);
        if (word.end_ns >= 0) {
          word.end_ns = std::max<std::int64_t>(0, word.end_ns + delta_ns);
        }
      }
    }
  }

  std::sort(out.lines.begin(), out.lines.end(),
            [](const LyricLine& a, const LyricLine& b) {
              return a.offset_ns < b.offset_ns;
            });
  return out;
}

std::vector<LyricLine> parse_lrc(std::string_view lrc) {
  return parse_lrc_with_offset(lrc).lines;
}

int active_line_index(const std::vector<LyricLine>& lines,
                      std::int64_t position_ns) {
  if (lines.empty() || position_ns < lines.front().offset_ns) {
    return -1;
  }
  int best = 0;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (lines[i].offset_ns <= position_ns) {
      best = static_cast<int>(i);
    } else {
      break;
    }
  }
  return best;
}

int active_word_index(const LyricLine& line, std::int64_t position_ns) {
  if (line.words.empty() || position_ns < line.words.front().offset_ns) {
    return -1;
  }
  int best = 0;
  for (std::size_t i = 0; i < line.words.size(); ++i) {
    if (line.words[i].offset_ns <= position_ns) {
      best = static_cast<int>(i);
    } else {
      break;
    }
  }
  return best;
}

}  // namespace radio::lyrics

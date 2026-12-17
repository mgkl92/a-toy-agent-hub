#include "common/path_glob.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agent_hub::common {
namespace {

constexpr std::size_t kMaxPathGlobLength = 1024;

char LowerAscii(char c) {
  if (c >= 'A' && c <= 'Z') {
    return static_cast<char>(c - 'A' + 'a');
  }
  return c;
}

bool CharMatches(char first, char second) {
  if (first == '?' || second == '?') {
    return true;
  }
  return LowerAscii(first) == LowerAscii(second);
}

std::vector<std::string> SplitSegments(std::string_view glob) {
  std::vector<std::string> segments;
  std::size_t start = 0;
  for (;;) {
    const std::size_t slash = glob.find('/', start);
    const std::size_t end =
        slash == std::string_view::npos ? glob.size() : slash;
    segments.emplace_back(glob.substr(start, end - start));
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1;
  }
  return segments;
}

bool IsDoubleStar(const std::string& segment) { return segment == "**"; }

// DP for whether two token sequences with star tokens and pairwise token
// matching share at least one common expansion.
template <typename First, typename Second, typename IsStar, typename Matches>
bool HasCommonMatch(const First& first, const Second& second,
                    IsStar is_star, Matches matches) {
  const std::size_t n = first.size();
  const std::size_t m = second.size();
  std::vector<std::vector<unsigned char>> dp(
      n + 1, std::vector<unsigned char>(m + 1, 0));
  dp[n][m] = 1;
  for (std::size_t j = m; j-- > 0;) {
    dp[n][j] = static_cast<unsigned char>(
        is_star(second[j]) && dp[n][j + 1]);
  }
  for (std::size_t i = n; i-- > 0;) {
    dp[i][m] = static_cast<unsigned char>(
        is_star(first[i]) && dp[i + 1][m]);
  }
  for (std::size_t i = n; i-- > 0;) {
    for (std::size_t j = m; j-- > 0;) {
      if (is_star(first[i]) || is_star(second[j])) {
        dp[i][j] =
            static_cast<unsigned char>(dp[i + 1][j] || dp[i][j + 1]);
      } else {
        dp[i][j] = static_cast<unsigned char>(
            matches(first[i], second[j]) && dp[i + 1][j + 1]);
      }
    }
  }
  return dp[0][0] != 0;
}

// Tests whether two single-segment globs (using '*' and '?') match at least
// one common string.
bool SegmentOverlap(std::string_view first, std::string_view second) {
  return HasCommonMatch(
      first, second, [](char c) { return c == '*'; },
      [](char a, char b) { return CharMatches(a, b); });
}

}  // namespace

bool ValidatePathGlob(std::string_view glob, std::string* error) {
  auto fail = [error](std::string message) {
    if (error != nullptr) {
      *error = std::move(message);
    }
    return false;
  };
  if (glob.empty()) {
    return fail("path glob must not be empty");
  }
  if (glob.size() > kMaxPathGlobLength) {
    return fail("path glob is too long");
  }
  if (glob.front() == '/') {
    return fail("path glob must be repo-relative");
  }
  if (glob.find('\\') != std::string_view::npos) {
    return fail("path glob must use '/' separators");
  }
  if (glob.find(':') != std::string_view::npos) {
    return fail("path glob must not contain a drive letter");
  }
  for (const char c : glob) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte == 0x7f) {
      return fail("path glob must not contain control characters");
    }
  }
  for (const std::string& segment : SplitSegments(glob)) {
    if (segment.empty()) {
      return fail("path glob must not contain empty path segments");
    }
    if (segment == "." || segment == "..") {
      return fail("path glob must not contain '.' or '..' segments");
    }
  }
  return true;
}

bool PathGlobsOverlap(std::string_view first, std::string_view second) {
  if (first.empty() || second.empty()) {
    return false;
  }
  const std::vector<std::string> first_segments = SplitSegments(first);
  const std::vector<std::string> second_segments = SplitSegments(second);
  return HasCommonMatch(
      first_segments, second_segments,
      [](const std::string& segment) { return IsDoubleStar(segment); },
      [](const std::string& a, const std::string& b) {
        return SegmentOverlap(a, b);
      });
}

}  // namespace agent_hub::common

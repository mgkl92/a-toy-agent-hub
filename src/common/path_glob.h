#ifndef AGENT_HUB_SRC_COMMON_PATH_GLOB_H_
#define AGENT_HUB_SRC_COMMON_PATH_GLOB_H_

#include <string>
#include <string_view>

namespace agent_hub::common {

// Validates a repo-relative POSIX path glob of at most 1024 bytes. Rejects
// empty globs, absolute paths, drive letters (any ':'), backslash separators,
// control characters, empty segments, and "." or ".." segments.
bool ValidatePathGlob(std::string_view glob, std::string* error);

// Returns true when both globs can match a common repo-relative path.
// Segments are separated by '/' and matched as:
//   - '*' matches zero or more characters within one segment;
//   - '?' matches exactly one character within one segment;
//   - a segment that is exactly "**" matches zero or more path segments.
// Literal characters are compared ASCII case-insensitively so overlapping
// patterns are conservatively refused on case-insensitive platforms too.
// '?' is treated as a wildcard on either side of the comparison.
// Callers must pass globs accepted by ValidatePathGlob.
bool PathGlobsOverlap(std::string_view first, std::string_view second);

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_PATH_GLOB_H_

#pragma once

#include <span>
#include <string_view>

namespace agent_hub::hub {

// Embedded web console assets generated at build time from web/ (Preact +
// Vite console). Definitions live in web_assets.cc so frontend changes do not
// recompile the HTTP server translation unit. The retired v1 sources remain
// under src/hub/web/ but are no longer embedded or served.
struct ConsoleAsset {
  std::string_view path;
  std::string_view content_type;
  std::string_view body;
};

std::string_view ConsoleIndexHtml();
std::span<const ConsoleAsset> ConsoleAssets();
const ConsoleAsset* FindConsoleAsset(std::string_view path);

}  // namespace agent_hub::hub

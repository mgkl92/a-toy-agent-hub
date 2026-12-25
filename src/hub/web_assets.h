#pragma once

#include <string_view>

namespace agent_hub::hub {

// Embedded web console assets generated at build time from web/ (React
// console). Definitions live in web_assets.cc so frontend changes do not
// recompile the HTTP server translation unit. The retired v1 sources remain
// under src/hub/web/ but are no longer embedded or served.
extern const std::string_view kConsoleIndexHtml;
extern const std::string_view kConsoleAppJs;
extern const std::string_view kConsoleAppCss;

}  // namespace agent_hub::hub

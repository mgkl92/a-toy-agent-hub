#pragma once

#include <string_view>

namespace agent_hub::hub {

// Embedded web assets generated at build time from src/hub/web (legacy v1)
// and web/ (React console). Definitions live in web_assets.cc so frontend
// changes do not recompile the HTTP server translation unit.
extern const std::string_view kIndexHtml;
extern const std::string_view kAppJs;
extern const std::string_view kAppCss;
extern const std::string_view kConsoleIndexHtml;
extern const std::string_view kConsoleAppJs;
extern const std::string_view kConsoleAppCss;

}  // namespace agent_hub::hub

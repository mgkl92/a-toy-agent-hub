#include "hub/web_assets.h"

namespace agent_hub::hub {
namespace {

#include "console_index_html_data.inc"
#include "console_app_js_data.inc"
#include "console_app_css_data.inc"
#include "console_vendor_js_data.inc"
#include "console_shared_js_data.inc"
#include "console_pages_sessions_js_data.inc"
#include "console_pages_ops_js_data.inc"
#include "console_pages_views_js_data.inc"

constexpr std::string_view MakeStringView(const char* data, std::size_t size) {
  return std::string_view(data, size - 1);
}

constexpr ConsoleAsset kConsoleAssets[] = {
    {"/console/assets/app.js", "text/javascript; charset=utf-8",
     MakeStringView(kConsoleAppJsData, sizeof(kConsoleAppJsData))},
    {"/console/assets/app.css", "text/css; charset=utf-8",
     MakeStringView(kConsoleAppCssData, sizeof(kConsoleAppCssData))},
    {"/console/assets/vendor.js", "text/javascript; charset=utf-8",
     MakeStringView(kConsoleVendorJsData, sizeof(kConsoleVendorJsData))},
    {"/console/assets/shared.js", "text/javascript; charset=utf-8",
     MakeStringView(kConsoleSharedJsData, sizeof(kConsoleSharedJsData))},
    {"/console/assets/pages-sessions.js", "text/javascript; charset=utf-8",
     MakeStringView(kConsolePagesSessionsJsData,
                    sizeof(kConsolePagesSessionsJsData))},
    {"/console/assets/pages-ops.js", "text/javascript; charset=utf-8",
     MakeStringView(kConsolePagesOpsJsData,
                    sizeof(kConsolePagesOpsJsData))},
    {"/console/assets/pages-views.js", "text/javascript; charset=utf-8",
     MakeStringView(kConsolePagesViewsJsData,
                    sizeof(kConsolePagesViewsJsData))},
};

}  // namespace

std::string_view ConsoleIndexHtml() {
  return MakeStringView(kConsoleIndexHtmlData, sizeof(kConsoleIndexHtmlData));
}

std::span<const ConsoleAsset> ConsoleAssets() { return kConsoleAssets; }

const ConsoleAsset* FindConsoleAsset(std::string_view path) {
  for (const ConsoleAsset& asset : kConsoleAssets) {
    if (asset.path == path) {
      return &asset;
    }
  }
  return nullptr;
}

}  // namespace agent_hub::hub

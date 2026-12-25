#include "hub/web_assets.h"

namespace agent_hub::hub {
namespace {

#include "console_index_html_data.inc"
#include "console_app_js_data.inc"
#include "console_app_css_data.inc"

}  // namespace

const std::string_view kConsoleIndexHtml(kConsoleIndexHtmlData,
                                         sizeof(kConsoleIndexHtmlData) - 1);
const std::string_view kConsoleAppJs(kConsoleAppJsData,
                                     sizeof(kConsoleAppJsData) - 1);
const std::string_view kConsoleAppCss(kConsoleAppCssData,
                                      sizeof(kConsoleAppCssData) - 1);

}  // namespace agent_hub::hub

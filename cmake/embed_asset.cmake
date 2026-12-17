# Generates a small C++ header that embeds one text asset as a raw string.
#
# Expected -D variables:
#   ASSET_INPUT  - path to the file to embed
#   ASSET_OUTPUT - path of the generated header
#   ASSET_SYMBOL - C++ constant name, e.g. kIndexHtml
file(READ "${ASSET_INPUT}" content)
if(content MATCHES "\\)AGENTHUB_ASSET\"")
  message(FATAL_ERROR "Asset contains the raw-string delimiter: ${ASSET_INPUT}")
endif()
file(WRITE "${ASSET_OUTPUT}"
"#pragma once

#include <string_view>

namespace agent_hub::hub {

inline constexpr std::string_view ${ASSET_SYMBOL} =
    R\"AGENTHUB_ASSET(${content})AGENTHUB_ASSET\";

}  // namespace agent_hub::hub
")

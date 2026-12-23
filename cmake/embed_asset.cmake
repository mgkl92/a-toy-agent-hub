# Generates a C++ include snippet that embeds one text asset as a raw string
# array. Definitions are compiled by src/hub/web_assets.cc.
#
# Expected -D variables:
#   ASSET_INPUT  - path to the file to embed
#   ASSET_OUTPUT - path of the generated .inc file
#   ASSET_SYMBOL - C++ constant prefix, e.g. kIndexHtml
file(READ "${ASSET_INPUT}" content)
if(content MATCHES "\\)AGENTHUB_ASSET\"")
  message(FATAL_ERROR "Asset contains the raw-string delimiter: ${ASSET_INPUT}")
endif()
file(WRITE "${ASSET_OUTPUT}"
"inline constexpr char ${ASSET_SYMBOL}Data[] =
    R\"AGENTHUB_ASSET(${content})AGENTHUB_ASSET\";
")

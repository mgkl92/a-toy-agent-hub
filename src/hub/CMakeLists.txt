set(HUB_WEB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/web")
set(HUB_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")

function(agent_hub_embed_asset input_file symbol output_header)
  add_custom_command(
    OUTPUT "${output_header}"
    COMMAND "${CMAKE_COMMAND}"
      "-DASSET_INPUT=${input_file}"
      "-DASSET_OUTPUT=${output_header}"
      "-DASSET_SYMBOL=${symbol}"
      -P "${PROJECT_SOURCE_DIR}/cmake/embed_asset.cmake"
    DEPENDS
      "${input_file}"
      "${PROJECT_SOURCE_DIR}/cmake/embed_asset.cmake"
    VERBATIM
  )
endfunction()

agent_hub_embed_asset(
  "${HUB_WEB_DIR}/index.html" kIndexHtml "${HUB_GEN_DIR}/index_html.h")
agent_hub_embed_asset(
  "${HUB_WEB_DIR}/app.js" kAppJs "${HUB_GEN_DIR}/app_js.h")
agent_hub_embed_asset(
  "${HUB_WEB_DIR}/app.css" kAppCss "${HUB_GEN_DIR}/app_css.h")

add_custom_target(agent_hub_web_assets
  DEPENDS
    "${HUB_GEN_DIR}/index_html.h"
    "${HUB_GEN_DIR}/app_js.h"
    "${HUB_GEN_DIR}/app_css.h"
)

add_executable(agent_hub_hub
  forge_client.cc
  git_hooks.cc
  main.cc
  http_server.cc
  sqlite.cc
  store.cc
  "${HUB_GEN_DIR}/index_html.h"
  "${HUB_GEN_DIR}/app_js.h"
  "${HUB_GEN_DIR}/app_css.h"
)
set_target_properties(agent_hub_hub PROPERTIES OUTPUT_NAME agent_hubd)

target_include_directories(agent_hub_hub PRIVATE "${HUB_GEN_DIR}")

target_link_libraries(agent_hub_hub
  PRIVATE
    agent_hub_common
    agent_hub_protocol
    sqlite3
    Boost::asio
    Boost::beast
    Boost::json
    OpenSSL::SSL
    OpenSSL::Crypto
    glog::glog
    Threads::Threads
)

if(WIN32)
  target_link_libraries(agent_hub_hub PRIVATE ws2_32 mswsock crypt32 bcrypt)
endif()

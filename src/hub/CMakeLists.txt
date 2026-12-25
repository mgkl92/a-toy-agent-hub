set(HUB_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
find_package(ZLIB REQUIRED)
set(HUB_FRONTEND_DIR "${PROJECT_SOURCE_DIR}/web")
set(HUB_WEBAPP_DIR "${CMAKE_CURRENT_BINARY_DIR}/webapp")
set(HUB_FRONTEND_STAMP "${CMAKE_CURRENT_BINARY_DIR}/webapp_node_modules.stamp")

if(WIN32)
  find_program(AGENT_HUB_NPM_EXECUTABLE NAMES npm.cmd npm)
else()
  find_program(AGENT_HUB_NPM_EXECUTABLE NAMES npm)
endif()
if(NOT AGENT_HUB_NPM_EXECUTABLE)
  message(FATAL_ERROR "Node.js and npm are required to build the embedded web console")
endif()

file(GLOB_RECURSE HUB_FRONTEND_SOURCES CONFIGURE_DEPENDS
  "${HUB_FRONTEND_DIR}/src/*"
)
list(APPEND HUB_FRONTEND_SOURCES
  "${HUB_FRONTEND_DIR}/index.html"
  "${HUB_FRONTEND_DIR}/vite.config.ts"
  "${HUB_FRONTEND_DIR}/tsconfig.json"
  "${HUB_FRONTEND_DIR}/package.json"
  "${HUB_FRONTEND_DIR}/package-lock.json"
)

add_custom_command(
  OUTPUT "${HUB_FRONTEND_STAMP}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${HUB_WEBAPP_DIR}"
  COMMAND "${AGENT_HUB_NPM_EXECUTABLE}" ci --no-audit --no-fund
  COMMAND "${CMAKE_COMMAND}" -E touch "${HUB_FRONTEND_STAMP}"
  WORKING_DIRECTORY "${HUB_FRONTEND_DIR}"
  DEPENDS
    "${HUB_FRONTEND_DIR}/package.json"
    "${HUB_FRONTEND_DIR}/package-lock.json"
  COMMENT "Installing web console dependencies"
  VERBATIM
)

add_custom_command(
  OUTPUT
    "${HUB_WEBAPP_DIR}/index.html"
    "${HUB_WEBAPP_DIR}/assets/app.js"
    "${HUB_WEBAPP_DIR}/assets/app.css"
    "${HUB_WEBAPP_DIR}/assets/vendor.js"
    "${HUB_WEBAPP_DIR}/assets/shared.js"
    "${HUB_WEBAPP_DIR}/assets/pages-sessions.js"
    "${HUB_WEBAPP_DIR}/assets/pages-ops.js"
    "${HUB_WEBAPP_DIR}/assets/pages-views.js"
  COMMAND "${CMAKE_COMMAND}" -E env
    "AGENT_HUB_FRONTEND_OUTDIR=${HUB_WEBAPP_DIR}"
    "${AGENT_HUB_NPM_EXECUTABLE}" run build
  WORKING_DIRECTORY "${HUB_FRONTEND_DIR}"
  DEPENDS
    "${HUB_FRONTEND_STAMP}"
    ${HUB_FRONTEND_SOURCES}
  COMMENT "Building web console"
  VERBATIM
)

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

set(HUB_WEB_ASSET_INCS
  "${HUB_GEN_DIR}/console_index_html_data.inc"
  "${HUB_GEN_DIR}/console_app_js_data.inc"
  "${HUB_GEN_DIR}/console_app_css_data.inc"
  "${HUB_GEN_DIR}/console_vendor_js_data.inc"
  "${HUB_GEN_DIR}/console_shared_js_data.inc"
  "${HUB_GEN_DIR}/console_pages_sessions_js_data.inc"
  "${HUB_GEN_DIR}/console_pages_ops_js_data.inc"
  "${HUB_GEN_DIR}/console_pages_views_js_data.inc"
)

agent_hub_embed_asset(
  "${HUB_WEBAPP_DIR}/index.html" kConsoleIndexHtml
  "${HUB_GEN_DIR}/console_index_html_data.inc")
agent_hub_embed_asset(
  "${HUB_WEBAPP_DIR}/assets/app.js" kConsoleAppJs
  "${HUB_GEN_DIR}/console_app_js_data.inc")
agent_hub_embed_asset(
  "${HUB_WEBAPP_DIR}/assets/app.css" kConsoleAppCss
  "${HUB_GEN_DIR}/console_app_css_data.inc")
agent_hub_embed_asset(
  "${HUB_WEBAPP_DIR}/assets/vendor.js" kConsoleVendorJs
  "${HUB_GEN_DIR}/console_vendor_js_data.inc")
agent_hub_embed_asset(
  "${HUB_WEBAPP_DIR}/assets/shared.js" kConsoleSharedJs
  "${HUB_GEN_DIR}/console_shared_js_data.inc")
agent_hub_embed_asset(
  "${HUB_WEBAPP_DIR}/assets/pages-sessions.js" kConsolePagesSessionsJs
  "${HUB_GEN_DIR}/console_pages_sessions_js_data.inc")
agent_hub_embed_asset(
  "${HUB_WEBAPP_DIR}/assets/pages-ops.js" kConsolePagesOpsJs
  "${HUB_GEN_DIR}/console_pages_ops_js_data.inc")
agent_hub_embed_asset(
  "${HUB_WEBAPP_DIR}/assets/pages-views.js" kConsolePagesViewsJs
  "${HUB_GEN_DIR}/console_pages_views_js_data.inc")

add_custom_target(agent_hub_web_assets
  DEPENDS
    ${HUB_WEB_ASSET_INCS}
)

add_executable(agent_hub_hub
  forge_client.cc
  git_hooks.cc
  main.cc
  http_server.cc
  sqlite.cc
  store.cc
  web_assets.cc
  web_assets.h
  ${HUB_WEB_ASSET_INCS}
)
add_dependencies(agent_hub_hub agent_hub_web_assets)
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
    ZLIB::ZLIB
    glog::glog
    Threads::Threads
)

if(WIN32)
  target_link_libraries(agent_hub_hub PRIVATE ws2_32 mswsock crypt32 bcrypt)
endif()

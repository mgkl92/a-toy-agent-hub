add_library(agent_hub_common STATIC
  crypto.cc
  exception_hooks.cc
  logging.cc
  path_glob.cc
)

target_include_directories(agent_hub_common PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(agent_hub_common
  PUBLIC
    agent_hub_build_options
    OpenSSL::Crypto
    glog::glog
)

add_library(agent_hub_protocol STATIC
  capabilities.cc
  checkpoint.cc
  messages.cc
)

target_include_directories(agent_hub_protocol PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(agent_hub_protocol
  PUBLIC
    agent_hub_build_options
    Boost::json
)

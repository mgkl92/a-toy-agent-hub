find_package(GTest CONFIG REQUIRED)

add_executable(agent_hub_blackbox_test
  hub_blackbox_test.cc
  support.cc
)

target_include_directories(agent_hub_blackbox_test
  PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/tests"
)

target_link_libraries(agent_hub_blackbox_test
  PRIVATE
    agent_hub_common
    agent_hub_protocol
    GTest::gtest
    Boost::asio
    Boost::beast
    Boost::json
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)

if(WIN32)
  target_link_libraries(agent_hub_blackbox_test
    PRIVATE ws2_32 mswsock crypt32 bcrypt)
endif()

add_dependencies(agent_hub_blackbox_test agent_hub_hub agent_hub_worker)

add_test(
  NAME hub_blackbox
  COMMAND agent_hub_blackbox_test
    "--hub-bin=$<TARGET_FILE:agent_hub_hub>"
    "--worker-bin=$<TARGET_FILE:agent_hub_worker>"
)
set_tests_properties(hub_blackbox PROPERTIES TIMEOUT 180)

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

# The pi extension is TypeScript loaded directly by Node's built-in type
# stripping when available; skip the test on hosts without that toolchain.
find_program(AGENT_HUB_NODE_EXECUTABLE NAMES node)
if(AGENT_HUB_NODE_EXECUTABLE)
  execute_process(
    COMMAND "${AGENT_HUB_NODE_EXECUTABLE}" -p
            "process.features.typescript ? 'yes' : 'no'"
    OUTPUT_VARIABLE AGENT_HUB_NODE_TS_SUPPORT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE AGENT_HUB_NODE_TS_RESULT
    ERROR_QUIET
  )
  if(AGENT_HUB_NODE_TS_RESULT EQUAL 0 AND
     AGENT_HUB_NODE_TS_SUPPORT STREQUAL "yes")
    add_test(
      NAME pi_extension
      COMMAND "${AGENT_HUB_NODE_EXECUTABLE}"
              "${CMAKE_CURRENT_SOURCE_DIR}/pi_extension_test.mjs"
              "${PROJECT_SOURCE_DIR}/integrations/pi/agent-hub.ts"
              "$<TARGET_FILE:agent_hub_hub>"
              "$<TARGET_FILE:agent_hub_worker>"
    )
    set_tests_properties(pi_extension PROPERTIES TIMEOUT 30)
  endif()
endif()

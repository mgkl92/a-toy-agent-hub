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
    sqlite3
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

find_program(AGENT_HUB_NODE_EXECUTABLE NAMES node)
set(AGENT_HUB_BLACKBOX_EXTRA_ARGS)
if(AGENT_HUB_NODE_EXECUTABLE)
  list(APPEND AGENT_HUB_BLACKBOX_EXTRA_ARGS
    "--node-bin=${AGENT_HUB_NODE_EXECUTABLE}"
    "--fake-acp=${CMAKE_CURRENT_SOURCE_DIR}/fake_acp_agent.mjs"
  )
endif()

add_test(
  NAME hub_blackbox
  COMMAND agent_hub_blackbox_test
    "--hub-bin=$<TARGET_FILE:agent_hub_hub>"
    "--worker-bin=$<TARGET_FILE:agent_hub_worker>"
    ${AGENT_HUB_BLACKBOX_EXTRA_ARGS}
)
set_tests_properties(hub_blackbox PROPERTIES TIMEOUT 600)

add_test(
  NAME frontend_assets
  COMMAND "${CMAKE_COMMAND}"
    "-DFRONTEND_DIST=${PROJECT_BINARY_DIR}/src/hub/webapp"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/frontend_assets_test.cmake"
)
set_tests_properties(frontend_assets PROPERTIES TIMEOUT 30)

find_program(AGENT_HUB_SH_EXECUTABLE NAMES sh)
if(AGENT_HUB_SH_EXECUTABLE)
  add_test(
    NAME repo_hygiene
    COMMAND "${AGENT_HUB_SH_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/repo_hygiene_test.sh"
  )
  set_tests_properties(repo_hygiene PROPERTIES TIMEOUT 120)
endif()

find_program(AGENT_HUB_POWERSHELL_EXECUTABLE NAMES pwsh powershell)
add_test(
  NAME package_smoke
  COMMAND "${CMAKE_COMMAND}"
    "-DBUILD_DIR=${PROJECT_BINARY_DIR}"
    "-DPACKAGE_DIR=${PROJECT_BINARY_DIR}/package-smoke"
    "-DHUB_NAME=$<TARGET_FILE_NAME:agent_hub_hub>"
    "-DWORKER_NAME=$<TARGET_FILE_NAME:agent_hub_worker>"
    "-DPOWERSHELL_EXECUTABLE=${AGENT_HUB_POWERSHELL_EXECUTABLE}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/package_smoke_test.cmake"
)
set_tests_properties(package_smoke PROPERTIES TIMEOUT 120)

# The pi extension is TypeScript loaded directly by Node's built-in type
# stripping when available; skip the test on hosts without that toolchain.
if(AGENT_HUB_NODE_EXECUTABLE)
  add_test(
    NAME acp_fixture
    COMMAND "${AGENT_HUB_NODE_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/acp_fixture_test.mjs"
            "${CMAKE_CURRENT_SOURCE_DIR}/fake_acp_agent.mjs"
  )
  set_tests_properties(acp_fixture PROPERTIES TIMEOUT 30)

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
  add_test(
    NAME kilocode_extension
    COMMAND "${AGENT_HUB_NODE_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/kilocode_extension_test.mjs"
            "${PROJECT_SOURCE_DIR}/integrations/kilocode"
            "$<TARGET_FILE:agent_hub_hub>"
            "$<TARGET_FILE:agent_hub_worker>"
  )
  set_tests_properties(kilocode_extension PROPERTIES TIMEOUT 45)

  add_test(
    NAME real_pi_smoke_script
    COMMAND "${AGENT_HUB_NODE_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/scripts/real_pi_acp_smoke.mjs"
            "--adapter-entry=${CMAKE_CURRENT_SOURCE_DIR}/fake_acp_agent.mjs"
            "--adapter-arg=--mode=success"
            "--no-cancel"
  )
  set_tests_properties(real_pi_smoke_script PROPERTIES TIMEOUT 30)
endif()

if(NOT DEFINED BUILD_DIR OR NOT DEFINED PACKAGE_DIR)
  message(FATAL_ERROR "package_smoke_test requires BUILD_DIR and PACKAGE_DIR")
endif()
if(NOT EXISTS "${BUILD_DIR}/CMakeCache.txt")
  message(FATAL_ERROR "build directory is not configured: ${BUILD_DIR}")
endif()

file(REMOVE_RECURSE "${PACKAGE_DIR}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${BUILD_DIR}" --prefix "${PACKAGE_DIR}"
  RESULT_VARIABLE install_result
  OUTPUT_VARIABLE install_output
  ERROR_VARIABLE install_error
)
if(NOT install_result EQUAL 0)
  message(FATAL_ERROR
    "cmake --install failed (${install_result}):\n"
    "${install_output}\n${install_error}")
endif()

if(NOT DEFINED HUB_NAME OR NOT DEFINED WORKER_NAME)
  message(FATAL_ERROR "package_smoke_test requires HUB_NAME and WORKER_NAME")
endif()

set(hub_path "${PACKAGE_DIR}/${HUB_NAME}")
set(worker_path "${PACKAGE_DIR}/${WORKER_NAME}")
foreach(binary IN ITEMS "${hub_path}" "${worker_path}")
  if(NOT EXISTS "${binary}")
    message(FATAL_ERROR "installed package is missing ${binary}")
  endif()
endforeach()

execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env
    --unset=PATH
    --unset=LD_LIBRARY_PATH
    --unset=DYLD_LIBRARY_PATH
    "${hub_path}" --help
  RESULT_VARIABLE hub_result
  OUTPUT_VARIABLE hub_help
  ERROR_VARIABLE hub_error
  TIMEOUT 20
)
if(NOT hub_result EQUAL 0 OR
   NOT hub_help MATCHES "Usage: agent_hubd" OR
   NOT hub_help MATCHES "--session-item-retention-ms")
  message(FATAL_ERROR
    "installed hub failed --help (${hub_result}):\n${hub_help}\n${hub_error}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env
    --unset=PATH
    --unset=LD_LIBRARY_PATH
    --unset=DYLD_LIBRARY_PATH
    "${worker_path}" --help
  RESULT_VARIABLE worker_result
  OUTPUT_VARIABLE worker_help
  ERROR_VARIABLE worker_error
  TIMEOUT 20
)
if(NOT worker_result EQUAL 0 OR
   NOT worker_help MATCHES "Usage: agent_worker" OR
   NOT worker_help MATCHES "--pi-web-dir")
  message(FATAL_ERROR
    "installed worker failed --help (${worker_result}):\n"
    "${worker_help}\n${worker_error}")
endif()

if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
  set(worker_installer "${PACKAGE_DIR}/install-worker-service.ps1")
  if(NOT EXISTS "${worker_installer}")
    message(FATAL_ERROR "missing Windows service installer: ${worker_installer}")
  endif()
  if(DEFINED POWERSHELL_EXECUTABLE AND
     EXISTS "${POWERSHELL_EXECUTABLE}")
    execute_process(
      COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass
        -File "${worker_installer}" --dry-run
        --binary "${worker_path}"
        --service-name "AgentHubWorker"
        --working-dir "${PACKAGE_DIR}/worker-work"
        --hub-url "ws://127.0.0.1:8787/ws/worker"
        --machine-id "machine-a"
        --token "secret&<value>"
        --ingest-token "ingest-secret"
      RESULT_VARIABLE ps_result
      OUTPUT_VARIABLE ps_output
      ERROR_VARIABLE ps_error
      TIMEOUT 30
    )
    if(NOT ps_result EQUAL 0)
      message(FATAL_ERROR
        "Windows service installer dry-run failed (${ps_result}):\n"
        "${ps_output}\n${ps_error}")
    endif()
    if(NOT ps_output MATCHES "ServiceName: AgentHubWorker" OR
       NOT ps_output MATCHES "WorkingDirectory: .*worker-work" OR
       NOT ps_output MATCHES "LogDirectory: .*worker-work.*logs" OR
       NOT ps_output MATCHES "ServiceArguments: service AgentHubWorker .*worker-work --hub-url ws://127\\.0\\.0\\.1:8787/ws/worker" OR
       NOT ps_output MATCHES "ImagePath: .*agent_worker[^\n]*service AgentHubWorker" OR
       NOT ps_output MATCHES "BinaryPath: .*agent_worker")
      message(FATAL_ERROR
        "unexpected Windows service installer output:\n${ps_output}")
    endif()
  endif()
else()
  set(worker_installer "${PACKAGE_DIR}/install-worker-service.sh")
  if(NOT EXISTS "${worker_installer}")
    message(FATAL_ERROR "missing POSIX service installer: ${worker_installer}")
  endif()

  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    set(hub_installer "${PACKAGE_DIR}/install-hub-service.sh")
    if(NOT EXISTS "${hub_installer}")
      message(FATAL_ERROR "missing systemd hub installer: ${hub_installer}")
    endif()
    execute_process(
      COMMAND "${hub_installer}" --print
        --binary "${hub_path}"
        --bind "127.0.0.1"
        --port "8787"
      RESULT_VARIABLE hub_unit_result
      OUTPUT_VARIABLE hub_unit
      ERROR_VARIABLE hub_unit_error
      TIMEOUT 20
    )
    if(NOT hub_unit_result EQUAL 0 OR
       NOT hub_unit MATCHES "\\[Unit\\]" OR
       NOT hub_unit MATCHES "\"--bind\" \"127\\.0\\.0\\.1\"" OR
       NOT hub_unit MATCHES "\"--port\" \"8787\"")
      message(FATAL_ERROR
        "hub systemd render failed (${hub_unit_result}):\n"
        "${hub_unit}\n${hub_unit_error}")
    endif()
  endif()

  execute_process(
    COMMAND "${worker_installer}" --print
      --binary "${worker_path}"
      --working-dir "${PACKAGE_DIR}/worker-work"
      --hub-url "ws://127.0.0.1:8787/ws/worker"
      --machine-id "machine-a"
      --token "secret&<value>"
      --ingest-token "ingest-secret"
    RESULT_VARIABLE worker_unit_result
    OUTPUT_VARIABLE worker_unit
    ERROR_VARIABLE worker_unit_error
    TIMEOUT 20
  )
  if(NOT worker_unit_result EQUAL 0)
    message(FATAL_ERROR
      "worker service render failed (${worker_unit_result}):\n"
      "${worker_unit}\n${worker_unit_error}")
  endif()
  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    if(NOT worker_unit MATCHES "<key>KeepAlive</key>" OR
       NOT worker_unit MATCHES "<key>ProcessType</key>" OR
       NOT worker_unit MATCHES "<string>Background</string>" OR
       NOT worker_unit MATCHES "<string>run</string>" OR
       NOT worker_unit MATCHES "worker-work" OR
       NOT worker_unit MATCHES "secret&amp;&lt;value&gt;")
      message(FATAL_ERROR
        "unexpected launchd plist output:\n${worker_unit}")
    endif()
  else()
    if(NOT worker_unit MATCHES "\\[Unit\\]" OR
       NOT worker_unit MATCHES "ExecStart=.* run .*--hub-url" OR
       NOT worker_unit MATCHES "\"--machine-id\" \"machine-a\"" OR
       NOT worker_unit MATCHES "worker-work")
      message(FATAL_ERROR
        "unexpected worker systemd unit output:\n${worker_unit}")
    endif()
  endif()
endif()

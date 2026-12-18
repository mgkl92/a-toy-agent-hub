cmake_minimum_required(VERSION 3.29)

if(POLICY CMP0207)
  cmake_policy(SET CMP0207 NEW)
endif()

project(agent_hub VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

option(AGENT_HUB_BUILD_TESTS "Build the black-box test suite" ON)
option(AGENT_HUB_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer (GCC/Clang)" OFF)

find_package(Boost CONFIG REQUIRED COMPONENTS asio beast filesystem json process system)
find_package(OpenSSL REQUIRED)
find_package(glog CONFIG REQUIRED)
find_package(Threads REQUIRED)

# Shared compile options. The spec mandates C++20, Google style conventions and
# exceptions/RTTI disabled; error handling uses error codes and StatusOr-style
# results instead.
add_library(agent_hub_build_options INTERFACE)
target_compile_features(agent_hub_build_options INTERFACE cxx_std_20)
target_compile_definitions(agent_hub_build_options INTERFACE
  $<$<PLATFORM_ID:Windows>:NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00>
)
if(MSVC)
  target_compile_options(agent_hub_build_options INTERFACE /W4 /permissive- /utf-8)
else()
  target_compile_options(agent_hub_build_options INTERFACE
    -Wall -Wextra -Wpedantic -fno-exceptions -fno-rtti
  )
endif()
if(AGENT_HUB_SANITIZE)
  if(MSVC)
    message(FATAL_ERROR "AGENT_HUB_SANITIZE is only supported with GCC/Clang")
  endif()
  target_compile_options(agent_hub_build_options INTERFACE
    -fsanitize=address,undefined -fno-omit-frame-pointer
  )
  target_link_options(agent_hub_build_options INTERFACE
    -fsanitize=address,undefined
  )
endif()

# Vendored SQLite amalgamation (see third_party/sqlite/README.md).
add_library(sqlite3 STATIC third_party/sqlite/sqlite3.c)
target_include_directories(sqlite3 PUBLIC third_party/sqlite)
target_compile_definitions(sqlite3 PRIVATE
  SQLITE_THREADSAFE=1
  SQLITE_DQS=0
  SQLITE_DEFAULT_FOREIGN_KEYS=1
  SQLITE_ENABLE_FTS5
  SQLITE_OMIT_LOAD_EXTENSION
)

add_subdirectory(src/common)
add_subdirectory(src/protocol)
add_subdirectory(src/hub)
add_subdirectory(src/worker)

# Flat per-platform package: executables, adjacent shared libraries and the
# OS-specific service installers. Install RPATH makes copied libraries next
# to the binaries resolvable without relying on the host loader path.
if(APPLE)
  set_target_properties(agent_hub_hub agent_hub_worker PROPERTIES
    INSTALL_RPATH "@loader_path"
  )
elseif(UNIX)
  set_target_properties(agent_hub_hub agent_hub_worker PROPERTIES
    INSTALL_RPATH "$ORIGIN"
  )
endif()

install(TARGETS agent_hub_hub agent_hub_worker
  RUNTIME_DEPENDENCY_SET agent_hub_runtime
  RUNTIME DESTINATION .
  LIBRARY DESTINATION .
)
set(AGENT_HUB_RUNTIME_DIRECTORIES)
if(WIN32)
  get_filename_component(AGENT_HUB_COMPILER_DIR "${CMAKE_CXX_COMPILER}"
                         DIRECTORY)
  set(AGENT_HUB_RUNTIME_DIRECTORIES
    DIRECTORIES "${AGENT_HUB_COMPILER_DIR}")
endif()
install(RUNTIME_DEPENDENCY_SET agent_hub_runtime
  DESTINATION .
  ${AGENT_HUB_RUNTIME_DIRECTORIES}
  PRE_EXCLUDE_REGEXES
    "api-ms-.*"
    "ext-ms-.*"
  POST_EXCLUDE_REGEXES
    ".*[Ss]ystem32.*"
    "^/lib/.*"
    "^/lib64/.*"
    "^/usr/lib/.*"
    "^/usr/lib64/.*"
    "^/System/.*"
)

if(WIN32)
  install(FILES packaging/install-worker-service.ps1 DESTINATION .)
elseif(APPLE)
  install(PROGRAMS packaging/install-worker-service.sh DESTINATION .)
elseif(UNIX)
  install(PROGRAMS
    packaging/install-hub-service.sh
    packaging/install-worker-service.sh
    DESTINATION .
  )
endif()

if(AGENT_HUB_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

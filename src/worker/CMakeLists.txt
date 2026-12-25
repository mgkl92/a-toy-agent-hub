add_executable(agent_hub_worker
  acp_client_connection.cc
  acp_item_assembler.cc
  acp_protocol.cc
  acp_runtime_process.cc
  config.cc
  gate_policy.cc
  git_worktree.cc
  ingest_server.cc
  main.cc
  managed_session_manager.cc
  pi_web_history.cc
  process_executor.cc
  spool.cc
  task_runner.cc
  windows_service.cc
  worker.cc
  workspace_manager.cc
)
set_target_properties(agent_hub_worker PROPERTIES OUTPUT_NAME agent_worker)

target_link_libraries(agent_hub_worker
  PRIVATE
    agent_hub_common
    agent_hub_protocol
    Boost::asio
    Boost::beast
    Boost::json
    Boost::process
    OpenSSL::SSL
    OpenSSL::Crypto
    glog::glog
    Threads::Threads
)

if(WIN32)
  target_link_libraries(agent_hub_worker PRIVATE
    ws2_32 mswsock crypt32 bcrypt advapi32)
endif()

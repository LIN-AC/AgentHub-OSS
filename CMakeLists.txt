cmake_minimum_required(VERSION 3.20)

project(agent_hub)

find_package(Threads REQUIRED)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_BUILD_TYPE Debug)
if(WIN32)
    set(cli_process_source src/cli_process_windows.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    set(cli_process_source src/cli_process_linux.cpp)
else()
    message(FATAL_ERROR "AgentHub supports Windows and Linux")
endif()

add_executable(agent_hub
    src/agent_hub.cpp
    src/agent_hub_error.cpp
    src/agent.cpp
    src/agent_repository.cpp
    src/auth_repository.cpp
    src/cli_adapter.cpp
    ${cli_process_source}
    src/cli_worker_pool.cpp
    src/codex_cli.cpp
    src/find_execute.cpp
    src/http_server.cpp
    src/hub_authorization.cpp
    src/qoder_cli.cpp
    src/sha256.cpp
    src/sqlite.cpp
    src/task.cpp
    src/task_batch.cpp
    src/task_database.cpp
    src/task_database_executor.cpp
    src/task_dispatcher.cpp
    src/task_execution.cpp
    src/task_http_json.cpp
    src/task_http_server.cpp
    src/task_coordinator.cpp
    src/task_repository.cpp
    src/task_rpc.cpp
    src/task_scheduler.cpp
    src/workbuddy_cli.cpp
    src/agent_session.cpp
    include/agent_session_repository.hpp
    src/agent_session_repository.cpp
    include/agent_hub_tool.hpp
)

target_include_directories(agent_hub PRIVATE include)
target_include_directories(agent_hub SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann_json/include")
target_link_libraries(agent_hub PRIVATE sqlite3 Threads::Threads)
if(WIN32)
    if(MINGW)
        target_link_options(agent_hub PRIVATE -municode)
    endif()
    target_sources(agent_hub PRIVATE
        src/cli_runtime.cpp
        src/cli_runtime_process_windows.cpp
        src/cli_runtime_jsonrpc.cpp
        src/cli_runtime_http_client_windows.cpp
        src/codex_app_server_runtime.cpp
        src/opencode_session_runtime.cpp
        src/task_cli_runtime_windows.cpp
    )
    target_link_libraries(agent_hub PRIVATE ws2_32 bcrypt iphlpapi)
else()
    target_link_libraries(agent_hub PRIVATE OpenSSL::Crypto)
endif()

# 独立的 CLI Runtime 消息追加验收工具，同时覆盖未接入 Hub 的 Qoder ACP 能力。
if(WIN32)
    add_executable(cli_runtime_append_tool
        src/cli_runtime.cpp
        src/cli_runtime_process_windows.cpp
        src/cli_runtime_jsonrpc.cpp
        src/cli_runtime_http_client_windows.cpp
        src/codex_app_server_runtime.cpp
        src/qoder_acp_runtime.cpp
        src/opencode_session_runtime.cpp
        src/agent_hub_error.cpp
        src/find_execute.cpp
        tests/cli_runtime_append_tool.cpp
    )
    target_include_directories(cli_runtime_append_tool PRIVATE include)
    target_include_directories(cli_runtime_append_tool SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann_json/include")
    target_link_libraries(cli_runtime_append_tool PRIVATE Threads::Threads ws2_32 iphlpapi)
endif()

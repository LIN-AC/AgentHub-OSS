cmake_minimum_required(VERSION 3.20)

project(agent_hub)

find_package(Threads REQUIRED)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_BUILD_TYPE Debug)
if(WIN32)
    set(cli_process_source src/cli_process_windows.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(cli_process_source src/cli_process_linux.cpp)
else()
    message(FATAL_ERROR "AgentHub supports Windows and Linux")
endif()

add_executable(agent_hub
    src/agent_hub.cpp
    src/agent_hub_error.cpp
    src/agent.cpp
    src/agent_repository.cpp
    src/cli_adapter.cpp
    ${cli_process_source}
    src/cli_worker_pool.cpp
    src/codex_cli.cpp
    src/find_execute.cpp
    src/http_server.cpp
    src/qoder_cli.cpp
    src/sqlite.cpp
    src/task.cpp
    src/task_database.cpp
    src/task_dispatcher.cpp
    src/task_execution.cpp
    src/task_http_json.cpp
    src/task_http_server.cpp
    src/task_reactor.cpp
    src/task_repository.cpp
    src/workbuddy_cli.cpp
    src/agent_session.cpp
    include/agent_session_repository.hpp
    src/agent_session_repository.cpp
    include/agent_hub_tool.hpp
)

target_include_directories(agent_hub PRIVATE include)
target_link_libraries(agent_hub PRIVATE sqlite3 Threads::Threads)
if(WIN32)
    target_link_libraries(agent_hub PRIVATE ws2_32)
endif()

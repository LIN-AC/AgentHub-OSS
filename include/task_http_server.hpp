#ifndef TASK_HTTP_SERVER_HPP
#define TASK_HTTP_SERVER_HPP

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

/** @brief HTTP 线程等待任务落库回执，通过 Reactor 提交任务和查询持久化结果。 */
void run_task_http_server(const std::filesystem::path &database, std::uint16_t port,
                          const std::string &token, std::size_t worker_count);

#endif

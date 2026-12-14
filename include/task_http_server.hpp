#ifndef TASK_HTTP_SERVER_HPP
#define TASK_HTTP_SERVER_HPP

#include <cstddef>
#include <cstdint>
#include <filesystem>

class HubAuthorization;

/** @brief HTTP 线程等待任务落库回执，通过 TaskCoordinator 提交任务和查询持久化结果。 */
void run_task_http_server(const std::filesystem::path &database, std::uint16_t port,
                          const HubAuthorization &authorization, std::size_t worker_count, bool dag_submission_enabled);

#endif

#ifndef TASK_CLI_RUNTIME_HPP
#define TASK_CLI_RUNTIME_HPP

#include <functional>
#include <string>

class CliRuntime;

/** @brief Windows Worker 的单任务原生 Runtime。只接收本次提示词和模型，收尾前撤下追加入口。 */
std::string run_codex_task_runtime(const std::string &prompt, const std::string &model,
                                   const std::function<void(CliRuntime *)> &publish);
std::string run_opencode_task_runtime(const std::string &prompt, const std::string &model,
                                      const std::function<void(CliRuntime *)> &publish);

#endif

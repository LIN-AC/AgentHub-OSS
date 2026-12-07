#ifndef CLI_PROCESS_HPP
#define CLI_PROCESS_HPP

#include <filesystem>
#include <string>
#include <vector>

/**
 * @brief 同步启动指定的原生 CLI，逐项传递 UTF-8 参数，并将输入发送到标准输入。
 *        退出码为 0 时返回标准输出，进程错误或非零退出时抛出 AgentHubError。
 *        需要同时检查成功退出时的标准错误，可通过 stderr_output 接收诊断文本。
 *        working_directory 为子进程的绝对工作目录，留空时继承当前目录。
 */
std::string run_cli_process(const std::filesystem::path &executable,
                            const std::vector<std::string> &arguments,
                            const std::string &input, std::string *stderr_output = nullptr,
                            const std::filesystem::path &working_directory = {});

#endif

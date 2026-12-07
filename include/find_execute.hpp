#ifndef FIND_EXECUTE_HPP
#define FIND_EXECUTE_HPP

#include <filesystem>
#include <string>

/** @brief 按 PATH 中的目录顺序查找程序名。Windows 下可省略 .exe，Linux 下要求可执行权限，未找到时抛出 AgentHubError。 */
std::filesystem::path find_executable(const std::string &name);

#endif

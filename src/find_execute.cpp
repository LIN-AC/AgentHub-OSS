#include <cstdlib>
#include <string_view>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "find_execute.hpp"

namespace fs = std::filesystem;

fs::path find_executable(const std::string &name)
{
    auto target = fs::u8path(name);
#ifdef _WIN32
    // 读取 Windows 原生宽字符 PATH，不修改进程的 locale。
    const auto *path_env = _wgetenv(L"PATH");
    constexpr wchar_t delimiter = L';';
    if (target.extension().empty())
        target += ".exe";
#else
    const auto *path_env = std::getenv("PATH");
    constexpr char delimiter = ':';
#endif

    if (!path_env || *path_env == 0)
        throw AgentHubError("PATH is empty");

    const std::basic_string_view path(path_env);
    std::size_t start = 0;
    while (start <= path.size())
    {
        const auto end = path.find(delimiter, start);
        const auto length = end == path.npos ? path.npos : end - start;
        const auto directory = path.substr(start, length);
        if (!directory.empty())
        {
            const auto full_path = fs::path(directory) / target;
            std::error_code error;
            if (fs::is_regular_file(full_path, error))
            {
#ifdef _WIN32
                return full_path;
#else
                if (access(full_path.c_str(), X_OK) == 0)
                    return full_path;
#endif
            }
        }

        if (end == path.npos)
            break;

        start = end + 1;
    }

    throw AgentHubError("Cannot locate executable in PATH: " + agent_hub_tool::path_to_utf8(target));
}

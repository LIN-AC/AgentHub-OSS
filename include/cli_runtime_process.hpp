#ifndef CLI_RUNTIME_PROCESS_HPP
#define CLI_RUNTIME_PROCESS_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * @brief 本次启动的长驻 CLI 子进程：管道读写、Hub 凭证过滤和退出收尾。
 *
 * 约束：
 * 1. 只服务本次 Runtime，不常驻、不复用、不入池；析构时关闭标准输入、等待退出，必要时结束进程并回收读线程。
 * 2. 子进程环境去掉 AGENT_HUB_TOKEN 和 AGENT_HUB_CALLER_CONFIG，其余照常继承；
 *    extra_environment 追加或覆盖同名变量。
 * 3. 平台句柄只存在于实现文件，接口不暴露 Windows 或 POSIX 类型。
 */
class CliRuntimeProcess
{
public:
    enum class LineStatus
    {
        Line,
        Timeout,
        Closed,
    };

    struct Options
    {
        std::filesystem::path executable;
        std::vector<std::string> arguments;
        std::filesystem::path working_directory;
        std::vector<std::pair<std::string, std::string>> extra_environment;
        std::chrono::milliseconds write_timeout{30000};
    };

    explicit CliRuntimeProcess(Options options);
    ~CliRuntimeProcess();

    CliRuntimeProcess(const CliRuntimeProcess &) = delete;
    CliRuntimeProcess &operator=(const CliRuntimeProcess &) = delete;

    /** @brief 写入一行（自动补换行）。管道已关闭或写入超时抛出 AgentHubError。 */
    void write_line(std::string_view line);

    /** @brief 读取一行。超时返回 Timeout，输出流结束且缓冲读空返回 Closed。 */
    LineStatus read_line(std::chrono::milliseconds timeout, std::string &line);

    bool alive() const;
    std::uint32_t process_id() const;

    /** @brief 标准错误尾部文本，仅用于诊断。 */
    std::string diagnostics() const;

    /** @brief 关闭管道并结束子进程，可重复调用。 */
    void stop();

private:
    struct State;
    std::unique_ptr<State> state_;
};

#endif

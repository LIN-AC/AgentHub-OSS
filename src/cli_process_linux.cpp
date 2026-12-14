#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "cli_process.hpp"

namespace
{
class ScopedFd
{
public:
    explicit ScopedFd(int fd = -1) : fd_(fd) {}
    ~ScopedFd()
    {
        if (fd_ >= 0)
            ::close(fd_);
    }

    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    ScopedFd(ScopedFd &&other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    ScopedFd &operator=(ScopedFd &&other) noexcept
    {
        if (this != &other)
        {
            reset(other.fd_);
            other.fd_ = -1;
        }
        return *this;
    }

    int get() const { return fd_; }

    void reset(int fd = -1)
    {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = fd;
    }

private:
    int fd_;
};

void validate_no_null(const std::string &text, const char *message)
{
    if (text.find('\0') != std::string::npos)
        throw AgentHubError(message);
}

void keep_above_standard_streams(ScopedFd &fd)
{
    if (fd.get() > STDERR_FILENO)
        return;

    int duplicate = -1;
    do
    {
        duplicate = ::fcntl(fd.get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    } while (duplicate < 0 && errno == EINTR);
    if (duplicate < 0)
    {
        const int error = errno;
        throw AgentHubError("Cannot duplicate CLI file descriptor", error);
    }
    fd.reset(duplicate);
}

ScopedFd open_temporary_file()
{
    std::error_code error;
    const auto directory = std::filesystem::temp_directory_path(error);
    if (error)
        throw AgentHubError("Cannot locate temporary directory", error.value());

    std::string path = (directory / "agent_hub_cliXXXXXX").native();
    const int fd = ::mkostemp(path.data(), O_CLOEXEC);
    if (fd < 0)
    {
        const int system_error = errno;
        throw AgentHubError("Cannot create temporary file", system_error);
    }

    ScopedFd file(fd);
    if (::unlink(path.c_str()) != 0)
    {
        const int system_error = errno;
        throw AgentHubError("Cannot remove CLI temporary file", system_error);
    }
    return file;
}

void rewind_file(int fd)
{
    if (::lseek(fd, 0, SEEK_SET) < 0)
    {
        const int error = errno;
        throw AgentHubError("Cannot rewind CLI temporary file", error);
    }
}

void write_input(int input, const std::string &text)
{
    for (std::size_t offset = 0; offset < text.size();)
    {
        const auto remaining = text.size() - offset;
        const std::size_t size = remaining > 4096 ? 4096 : remaining;
        ssize_t written = -1;
        do
        {
            written = ::write(input, text.data() + offset, size);
        } while (written < 0 && errno == EINTR);
        if (written < 0)
        {
            const int error = errno;
            throw AgentHubError("Cannot write CLI input", error);
        }
        if (written == 0)
            throw AgentHubError("Cannot write CLI input: no bytes written");
        offset += static_cast<std::size_t>(written);
    }
    // 子进程继承文件当前位置，从开头读取完整的输入。
    rewind_file(input);
}

std::string read_output(int output)
{
    rewind_file(output);
    std::string text;
    char buffer[4096];
    for (;;)
    {
        ssize_t count = -1;
        do
        {
            count = ::read(output, buffer, sizeof(buffer));
        } while (count < 0 && errno == EINTR);
        if (count < 0)
        {
            const int error = errno;
            throw AgentHubError("Cannot read CLI output", error);
        }
        if (count == 0)
            break;
        text.append(buffer, static_cast<std::size_t>(count));
    }
    return text;
}

constexpr std::size_t max_error_length = 2048;

[[noreturn]] void report_child_error(int error_pipe, int error)
{
    const char *data = reinterpret_cast<const char *>(&error);
    std::size_t offset = 0;
    while (offset < sizeof(error))
    {
        const ssize_t written = ::write(error_pipe, data + offset, sizeof(error) - offset);
        if (written > 0)
        {
            offset += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR)
            continue;
        break;
    }
    ::_exit(127);
}

enum class ChildErrorReadResult
{
    no_error,
    child_error,
    read_error
};

ChildErrorReadResult read_child_error(int error_pipe, int &child_error, int &read_error)
{
    char *data = reinterpret_cast<char *>(&child_error);
    std::size_t offset = 0;
    while (offset < sizeof(child_error))
    {
        const ssize_t count = ::read(error_pipe, data + offset, sizeof(child_error) - offset);
        if (count > 0)
        {
            offset += static_cast<std::size_t>(count);
            continue;
        }
        if (count == 0)
            break;
        if (errno == EINTR)
            continue;
        read_error = errno;
        return ChildErrorReadResult::read_error;
    }

    if (offset == sizeof(child_error))
        return ChildErrorReadResult::child_error;
    if (offset != 0)
    {
        read_error = EPROTO;
        return ChildErrorReadResult::read_error;
    }
    return ChildErrorReadResult::no_error;
}

std::string read_failure_diagnostic(int diagnostics, int output)
{
    std::string error = read_output(diagnostics);
    if (agent_hub_tool::is_blank(error))
        error = read_output(output);
    agent_hub_tool::keep_tail(error, max_error_length);
    return error;
}
}

std::string run_cli_process(const std::filesystem::path &executable,
                            const std::vector<std::string> &arguments,
                            const std::string &input, std::string *stderr_output,
                            const std::filesystem::path &working_directory)
{
    const std::string program = agent_hub_tool::path_to_utf8(executable.filename());
    validate_no_null(executable.native(), "CLI executable contains a null character");
    for (const auto &argument : arguments)
        validate_no_null(argument, "CLI argument contains a null character");
    const std::string child_directory = working_directory.native();
    validate_no_null(child_directory, "CLI working directory contains a null character");

    std::error_code path_error;
    const auto absolute_executable = std::filesystem::absolute(executable, path_error);
    if (path_error)
        throw AgentHubError("Cannot resolve " + program, path_error.value());
    const std::string resolved_executable = absolute_executable.native();

    // fork 前准备 argv 和 envp，子进程不再分配内存。
    std::vector<char *> argv;
    argv.reserve(arguments.size() + 2);
    argv.push_back(const_cast<char *>(resolved_executable.c_str()));
    for (const auto &argument : arguments)
        argv.push_back(const_cast<char *>(argument.c_str()));
    argv.push_back(nullptr);

    // Hub 的认证配置只在父进程使用，平台 CLI 继承其余环境变量。
    std::vector<char *> envp;
    for (char **entry = ::environ; entry != nullptr && *entry != nullptr; ++entry)
    {
        const std::string_view variable(*entry);
        const auto name = variable.substr(0, variable.find('='));
        if (name != "AGENT_HUB_TOKEN" && name != "AGENT_HUB_CALLER_CONFIG")
            envp.push_back(*entry);
    }
    envp.push_back(nullptr);

    // 用独立的临时文件重定向输入、答复和诊断，等待子进程时无需同时读取管道。
    auto input_file = open_temporary_file();
    auto output = open_temporary_file();
    auto diagnostics = open_temporary_file();

    int error_descriptors[2] = {-1, -1};
    if (::pipe2(error_descriptors, O_CLOEXEC) != 0)
    {
        const int error = errno;
        throw AgentHubError("Cannot create CLI process error pipe", error);
    }
    ScopedFd error_read(error_descriptors[0]);
    ScopedFd error_write(error_descriptors[1]);

    // 即使父进程的标准描述符原本关闭，也不让源描述符与 dup2 的目标重名。
    keep_above_standard_streams(input_file);
    keep_above_standard_streams(output);
    keep_above_standard_streams(diagnostics);
    keep_above_standard_streams(error_read);
    keep_above_standard_streams(error_write);

    write_input(input_file.get(), input);

    const pid_t child = ::fork();
    if (child < 0)
    {
        const int error = errno;
        throw AgentHubError("Cannot start " + program, error);
    }

    if (child == 0)
    {
        error_read.reset();
        if (!child_directory.empty() && ::chdir(child_directory.c_str()) != 0)
            report_child_error(error_write.get(), errno);
        if (::dup2(input_file.get(), STDIN_FILENO) < 0)
            report_child_error(error_write.get(), errno);
        if (::dup2(output.get(), STDOUT_FILENO) < 0)
            report_child_error(error_write.get(), errno);
        if (::dup2(diagnostics.get(), STDERR_FILENO) < 0)
            report_child_error(error_write.get(), errno);

        input_file.reset();
        output.reset();
        diagnostics.reset();
        // error_write 保持打开以报告 execve 错误，并在成功执行时由 CLOEXEC 关闭。
        ::execve(resolved_executable.c_str(), argv.data(), envp.data());
        report_child_error(error_write.get(), errno);
    }

    error_write.reset();
    int child_error = 0;
    int status_read_error = 0;
    const auto child_error_result = read_child_error(error_read.get(), child_error, status_read_error);
    error_read.reset();

    int status = 0;
    pid_t waited = -1;
    do
    {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0)
    {
        const int error = errno;
        throw AgentHubError("Cannot wait for " + program, error);
    }

    // 从 fork 到回收子进程之间不抛出异常，避免留下僵尸进程。
    if (child_error_result == ChildErrorReadResult::read_error)
        throw AgentHubError("Cannot read CLI process status", status_read_error);
    if (child_error_result == ChildErrorReadResult::child_error)
        throw AgentHubError("Cannot start " + program, child_error);

    if (WIFSIGNALED(status))
    {
        std::string error = read_failure_diagnostic(diagnostics.get(), output.get());
        throw AgentHubError(program + " terminated by signal", WTERMSIG(status), error);
    }
    if (!WIFEXITED(status))
        throw AgentHubError("Cannot read exit code for " + program);

    // Qoder 的文本模式有时把错误写到标准输出。退出码始终决定调用是否成功。
    const int exit_code = WEXITSTATUS(status);
    if (exit_code != 0)
    {
        std::string error = read_failure_diagnostic(diagnostics.get(), output.get());
        throw AgentHubError(program + " exited", exit_code, error);
    }

    if (stderr_output != nullptr)
    {
        *stderr_output = read_output(diagnostics.get());
        agent_hub_tool::keep_tail(*stderr_output, max_error_length);
    }

    // CLI 用结尾换行分隔输出，任务摘要保留正文和其中的换行。
    std::string summary = read_output(output.get());
    agent_hub_tool::strip_line_endings(summary);
    return summary;
}

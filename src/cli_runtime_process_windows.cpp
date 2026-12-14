#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <iterator>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "cli_runtime_process.hpp"
#include "thread_queue.hpp"

namespace
{
struct CloseHandleOnExit
{
    void operator()(HANDLE handle) const
    {
        if (handle != nullptr)
            CloseHandle(handle);
    }
};

using OwnedHandle = std::unique_ptr<void, CloseHandleOnExit>;

struct DeleteAttributeListOnExit
{
    void operator()(void *list) const
    {
        DeleteProcThreadAttributeList(static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list));
    }
};

constexpr std::size_t max_diagnostics_length = 8192;
constexpr DWORD pipe_buffer_size = 4096;

bool same_name(std::wstring_view left, std::wstring_view right)
{
    const auto length = static_cast<int>(left.size());
    if (length != static_cast<int>(right.size()))
        return false;
    const int comparison = CompareStringOrdinal(left.data(), length, right.data(), length, TRUE);
    if (comparison == 0)
        throw AgentHubError("Cannot compare runtime environment variable name", GetLastError());
    return comparison == CSTR_EQUAL;
}

bool is_hub_credential(std::wstring_view name)
{
    constexpr std::wstring_view credential_names[]{L"AGENT_HUB_TOKEN", L"AGENT_HUB_CALLER_CONFIG"};
    for (const auto credential : credential_names)
    {
        if (same_name(name, credential))
            return true;
    }
    return false;
}

std::wstring wide_text(std::string_view text)
{
    if (text.find('\0') != std::string_view::npos)
        throw AgentHubError("Runtime process argument contains a null character");
    if (text.empty())
        return std::wstring{};

    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
    if (size == 0)
        throw AgentHubError("Cannot decode runtime process argument", GetLastError());

    std::wstring decoded(size, L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                            decoded.data(), size) == 0)
        throw AgentHubError("Cannot decode runtime process argument", GetLastError());
    return decoded;
}

std::wstring quote_argument(const std::wstring &argument)
{
    // Windows 子进程用双引号分组，紧邻引号的反斜杠按命令行解析规则转义。
    std::wstring quoted = L"\"";
    std::size_t backslashes = 0;
    for (const wchar_t character : argument)
    {
        if (character == L'\\')
        {
            ++backslashes;
            continue;
        }
        if (character == L'\"')
            quoted.append(backslashes + 1, L'\\');
        quoted.append(backslashes, L'\\');
        quoted.push_back(character);
        backslashes = 0;
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'\"');
    return quoted;
}

std::vector<wchar_t> runtime_environment(
    const std::vector<std::pair<std::string, std::string>> &extra_environment)
{
    const std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> snapshot(
        GetEnvironmentStringsW(), FreeEnvironmentStringsW);
    if (!snapshot)
        throw AgentHubError("Cannot read runtime environment");

    std::vector<std::wstring> verbatim;
    std::vector<std::pair<std::wstring, std::wstring>> variables;
    for (auto *entry = snapshot.get(); *entry != L'\0';)
    {
        const std::wstring_view variable(entry);
        entry += variable.size() + 1;
        if (variable.empty())
            continue;
        // 以等号开头的驱动器条目（如 =C:）原样继承。
        if (variable.front() == L'=')
        {
            verbatim.emplace_back(variable);
            continue;
        }
        const auto separator = variable.find(L'=');
        if (separator == std::wstring_view::npos)
            continue;
        const std::wstring name(variable.substr(0, separator));
        if (is_hub_credential(name))
            continue;
        variables.emplace_back(name, std::wstring(variable.substr(separator + 1)));
    }

    for (const auto &entry : extra_environment)
    {
        const auto name = wide_text(entry.first);
        const auto value = wide_text(entry.second);
        auto found = std::find_if(variables.begin(), variables.end(),
                                  [&name](const auto &item) { return same_name(item.first, name); });
        if (found != variables.end())
            found->second = value;
        else
            variables.emplace_back(name, value);
    }

    std::vector<wchar_t> block;
    for (const auto &entry : verbatim)
    {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    for (const auto &variable : variables)
    {
        block.insert(block.end(), variable.first.begin(), variable.first.end());
        block.push_back(L'=');
        block.insert(block.end(), variable.second.begin(), variable.second.end());
        block.push_back(L'\0');
    }
    if (block.empty())
        block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

std::wstring unique_pipe_name(int index)
{
    std::random_device device;
    wchar_t buffer[128];
    const int written = std::swprintf(
        buffer, std::size(buffer), L"\\\\.\\pipe\\agenthub-runtime-%lu-%llu-%lu-%d",
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned long long>(GetTickCount64()),
        static_cast<unsigned long>(device()), index);
    if (written <= 0)
        throw AgentHubError("Cannot build runtime pipe name");
    return std::wstring(buffer, static_cast<std::size_t>(written));
}

struct PipeEnds
{
    OwnedHandle parent;
    OwnedHandle child;
};

PipeEnds create_pipe(int index, bool parent_writes)
{
    const auto name = unique_pipe_name(index);
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    if (parent_writes)
    {
        HANDLE child_read = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_INBOUND,
                                             PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1,
                                             pipe_buffer_size, pipe_buffer_size, 0, &security);
        if (child_read == INVALID_HANDLE_VALUE)
            throw AgentHubError("Cannot create runtime input pipe", GetLastError());
        OwnedHandle child(child_read);

        HANDLE parent_write = CreateFileW(name.c_str(), GENERIC_WRITE, 0, &security, OPEN_EXISTING,
                                          FILE_FLAG_OVERLAPPED, nullptr);
        if (parent_write == INVALID_HANDLE_VALUE)
            throw AgentHubError("Cannot open runtime input pipe", GetLastError());
        return {OwnedHandle(parent_write), std::move(child)};
    }

    HANDLE parent_read = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
                                          PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1,
                                          pipe_buffer_size, pipe_buffer_size, 0, &security);
    if (parent_read == INVALID_HANDLE_VALUE)
        throw AgentHubError("Cannot create runtime output pipe", GetLastError());
    OwnedHandle parent(parent_read);

    HANDLE child_write = CreateFileW(name.c_str(), GENERIC_WRITE, 0, &security, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
    if (child_write == INVALID_HANDLE_VALUE)
        throw AgentHubError("Cannot open runtime output pipe", GetLastError());
    return {std::move(parent), OwnedHandle(child_write)};
}

class OverlappedReader
{
public:
    OverlappedReader(HANDLE handle, HANDLE stop_event)
        : handle_(handle), stop_event_(stop_event),
          event_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
    {
        if (!event_)
            throw AgentHubError("Cannot create runtime read event", GetLastError());
    }

    bool read(char *buffer, DWORD size, DWORD &count)
    {
        OVERLAPPED overlapped{};
        overlapped.hEvent = event_.get();
        ResetEvent(event_.get());
        count = 0;
        if (ReadFile(handle_, buffer, size, &count, &overlapped))
            return count != 0;

        const DWORD error = GetLastError();
        if (error != ERROR_IO_PENDING)
            return false;

        HANDLE waits[]{event_.get(), stop_event_};
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0)
        {
            // 收尾时必须等这次读取真正结束，否则缓冲区可能在返回后仍被写入。
            CancelIoEx(handle_, &overlapped);
            DWORD ignored = 0;
            GetOverlappedResult(handle_, &overlapped, &ignored, TRUE);
            return false;
        }
        if (!GetOverlappedResult(handle_, &overlapped, &count, FALSE))
            return false;
        return count != 0;
    }

private:
    HANDLE handle_;
    HANDLE stop_event_;
    OwnedHandle event_;
};

void write_all(HANDLE handle, std::string_view text, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (std::size_t offset = 0; offset < text.size();)
    {
        const auto remaining = text.size() - offset;
        const DWORD size = static_cast<DWORD>(remaining > pipe_buffer_size ? pipe_buffer_size : remaining);

        const OwnedHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event)
            throw AgentHubError("Cannot create runtime write event", GetLastError());

        OVERLAPPED overlapped{};
        overlapped.hEvent = event.get();
        DWORD written = 0;
        if (!WriteFile(handle, text.data() + offset, size, &written, &overlapped))
        {
            const DWORD error = GetLastError();
            if (error != ERROR_IO_PENDING)
                throw AgentHubError("Cannot write to runtime process", error);

            const auto left = deadline - std::chrono::steady_clock::now();
            const auto left_ms = std::chrono::duration_cast<std::chrono::milliseconds>(left).count();
            const DWORD wait = left_ms > 0 ? WaitForSingleObject(event.get(), static_cast<DWORD>(left_ms))
                                           : WAIT_TIMEOUT;
            if (wait != WAIT_OBJECT_0)
            {
                CancelIoEx(handle, &overlapped);
                DWORD ignored = 0;
                GetOverlappedResult(handle, &overlapped, &ignored, TRUE);
                throw AgentHubError("Writing to runtime process timed out");
            }
            if (!GetOverlappedResult(handle, &overlapped, &written, FALSE))
                throw AgentHubError("Cannot write to runtime process", GetLastError());
        }
        if (written == 0)
            throw AgentHubError("Cannot write to runtime process: no bytes written");
        offset += written;
    }
}

void read_lines(HANDLE handle, HANDLE stop_event, ThreadQueue<std::string> &lines,
                std::atomic<bool> &closed)
{
    try
    {
        OverlappedReader reader(handle, stop_event);
        std::string pending;
        char buffer[4096];
        DWORD count = 0;
        while (reader.read(buffer, sizeof(buffer), count))
        {
            pending.append(buffer, count);
            for (;;)
            {
                const auto newline = pending.find('\n');
                if (newline == std::string::npos)
                    break;
                std::string line = pending.substr(0, newline);
                pending.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                lines.push(std::move(line));
            }
        }
        if (!pending.empty())
        {
            if (pending.back() == '\r')
                pending.pop_back();
            lines.push(std::move(pending));
        }
    }
    catch (const std::exception &)
    {
        // 读线程只搬运输出，异常按输出结束处理。
    }
    lines.close();
    closed.store(true);
}

void read_diagnostics(HANDLE handle, HANDLE stop_event, std::mutex &mutex, std::string &diagnostics)
{
    try
    {
        OverlappedReader reader(handle, stop_event);
        std::string text;
        char buffer[4096];
        DWORD count = 0;
        while (reader.read(buffer, sizeof(buffer), count))
        {
            text.append(buffer, count);
            agent_hub_tool::keep_tail(text, max_diagnostics_length);
        }
        const std::lock_guard<std::mutex> lock(mutex);
        diagnostics = std::move(text);
    }
    catch (const std::exception &)
    {
        // 诊断读取失败不影响主流程。
    }
}
}

struct CliRuntimeProcess::State
{
    Options options;
    OwnedHandle process;
    OwnedHandle stdin_write;
    OwnedHandle stdout_read;
    OwnedHandle stderr_read;
    OwnedHandle stop_event;
    std::thread stdout_thread;
    std::thread stderr_thread;
    ThreadQueue<std::string> lines;
    std::atomic<bool> output_closed{false};
    std::atomic<bool> stopped{false};
    std::mutex write_mutex;
    mutable std::mutex diagnostics_mutex;
    std::string diagnostics;
    std::uint32_t process_id = 0;
};

CliRuntimeProcess::CliRuntimeProcess(Options options)
    : state_(std::make_unique<State>())
{
    try
    {
        State &state = *state_;
        state.options = std::move(options);
        const auto &executable = state.options.executable;
        if (executable.empty())
            throw AgentHubError("Runtime process requires an executable");

        std::wstring command = quote_argument(executable.native());
        for (const auto &argument : state.options.arguments)
        {
            command.push_back(L' ');
            command += quote_argument(wide_text(argument));
        }

        auto input = create_pipe(0, true);
        auto output = create_pipe(1, false);
        auto errors = create_pipe(2, false);

        HANDLE inherited_handles[]{input.child.get(), output.child.get(), errors.child.get()};
        SIZE_T attributes_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attributes_size);
        if (attributes_size == 0)
            throw AgentHubError("Cannot size runtime process attributes", GetLastError());

        std::vector<unsigned char> attributes_storage(attributes_size);
        auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes_storage.data());
        if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributes_size))
            throw AgentHubError("Cannot initialize runtime process attributes", GetLastError());
        const std::unique_ptr<void, DeleteAttributeListOnExit> attributes_cleanup(attributes);
        if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       inherited_handles, sizeof(inherited_handles), nullptr, nullptr))
            throw AgentHubError("Cannot set runtime inherited handles", GetLastError());

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = input.child.get();
        startup.StartupInfo.hStdOutput = output.child.get();
        startup.StartupInfo.hStdError = errors.child.get();
        startup.lpAttributeList = attributes;

        auto environment = runtime_environment(state.options.extra_environment);
        const wchar_t *child_directory =
            state.options.working_directory.empty() ? nullptr : state.options.working_directory.c_str();

        PROCESS_INFORMATION process_info{};
        if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                            environment.data(), child_directory, &startup.StartupInfo, &process_info))
            throw AgentHubError("Cannot start " + agent_hub_tool::path_to_utf8(executable.filename()),
                                GetLastError());

        state.process.reset(process_info.hProcess);
        const OwnedHandle thread(process_info.hThread);
        state.process_id = GetProcessId(process_info.hProcess);

        // 父进程只保留自己那一端，子进程那一端在启动后立即关闭。
        input.child.reset();
        output.child.reset();
        errors.child.reset();
        state.stdin_write = std::move(input.parent);
        state.stdout_read = std::move(output.parent);
        state.stderr_read = std::move(errors.parent);

        state.stop_event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!state.stop_event)
            throw AgentHubError("Cannot create runtime stop event", GetLastError());

        state.stdout_thread = std::thread(read_lines, state.stdout_read.get(), state.stop_event.get(),
                                          std::ref(state.lines), std::ref(state.output_closed));
        state.stderr_thread = std::thread(read_diagnostics, state.stderr_read.get(),
                                          state.stop_event.get(), std::ref(state.diagnostics_mutex),
                                          std::ref(state.diagnostics));
    }
    catch (...)
    {
        stop();
        throw;
    }
}

CliRuntimeProcess::~CliRuntimeProcess()
{
    stop();
}

void CliRuntimeProcess::write_line(std::string_view line)
{
    State &state = *state_;
    std::string payload(line);
    payload.push_back('\n');

    const std::lock_guard<std::mutex> lock(state.write_mutex);
    if (!state.stdin_write)
        throw AgentHubError("Runtime process input is closed");
    write_all(state.stdin_write.get(), payload, state.options.write_timeout);
}

CliRuntimeProcess::LineStatus CliRuntimeProcess::read_line(std::chrono::milliseconds timeout,
                                                           std::string &line)
{
    State &state = *state_;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;)
    {
        auto value = state.lines.pop_until(deadline);
        if (value)
        {
            line = std::move(*value);
            return LineStatus::Line;
        }
        if (state.output_closed.load())
            return LineStatus::Closed;
        if (std::chrono::steady_clock::now() >= deadline)
            return LineStatus::Timeout;
    }
}

bool CliRuntimeProcess::alive() const
{
    const State &state = *state_;
    if (!state.process)
        return false;
    return WaitForSingleObject(state.process.get(), 0) == WAIT_TIMEOUT;
}

std::uint32_t CliRuntimeProcess::process_id() const
{
    return state_->process_id;
}

std::string CliRuntimeProcess::diagnostics() const
{
    const State &state = *state_;
    const std::lock_guard<std::mutex> lock(state.diagnostics_mutex);
    return state.diagnostics;
}

void CliRuntimeProcess::stop()
{
    State &state = *state_;
    if (state.stopped.exchange(true))
        return;

    if (state.stop_event)
        SetEvent(state.stop_event.get());
    {
        const std::lock_guard<std::mutex> lock(state.write_mutex);
        state.stdin_write.reset();
    }
    if (state.stdout_thread.joinable())
        state.stdout_thread.join();
    if (state.stderr_thread.joinable())
        state.stderr_thread.join();

    if (state.stdout_read)
    {
        CancelIoEx(state.stdout_read.get(), nullptr);
        state.stdout_read.reset();
    }
    if (state.stderr_read)
    {
        CancelIoEx(state.stderr_read.get(), nullptr);
        state.stderr_read.reset();
    }

    if (state.process)
    {
        if (WaitForSingleObject(state.process.get(), 5000) != WAIT_OBJECT_0)
        {
            // 结束请求成功不等于进程已退出。析构路径只记录未确认的退出，不覆盖任务的原始结果。
            const DWORD terminate_error = TerminateProcess(state.process.get(), 1) ? ERROR_SUCCESS : GetLastError();
            const DWORD wait = WaitForSingleObject(state.process.get(), 2000);
            if (wait != WAIT_OBJECT_0)
            {
                const DWORD wait_error = wait == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
                std::fprintf(stderr, "Cannot confirm Runtime process %lu exit (terminate error %lu, wait %lu, error %lu)\n",
                             static_cast<unsigned long>(state.process_id), terminate_error, wait, wait_error);
            }
        }
    }

    state.lines.close();
    state.output_closed.store(true);
}

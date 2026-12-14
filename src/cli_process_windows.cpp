#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <memory>
#include <string_view>
#include <vector>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "cli_process.hpp"

namespace
{
struct CloseHandleOnExit
{
    void operator()(HANDLE handle) const
    {
        CloseHandle(handle);
    }
};

using ScopedHandle = std::unique_ptr<void, CloseHandleOnExit>;

struct DeleteAttributeListOnExit
{
    void operator()(void *list) const
    {
        DeleteProcThreadAttributeList(static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list));
    }
};

bool is_hub_credential(std::wstring_view name)
{
    constexpr std::wstring_view credential_names[]{L"AGENT_HUB_TOKEN", L"AGENT_HUB_CALLER_CONFIG"};
    for (const auto credential : credential_names)
    {
        if (name.size() != credential.size())
            continue;
        const auto length = static_cast<int>(name.size());
        const int comparison = CompareStringOrdinal(name.data(), length, credential.data(), length, TRUE);
        if (comparison == 0)
            throw AgentHubError("Cannot compare CLI environment variable name", GetLastError());
        if (comparison == CSTR_EQUAL)
            return true;
    }
    return false;
}

std::vector<wchar_t> cli_environment()
{
    const std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> snapshot(
        GetEnvironmentStringsW(), FreeEnvironmentStringsW);
    if (!snapshot)
        throw AgentHubError("Cannot read CLI environment");

    std::vector<wchar_t> environment;
    for (auto *entry = snapshot.get(); *entry != L'\0';)
    {
        const std::wstring_view variable(entry);
        entry += variable.size() + 1;
        // 以等号开头的驱动器条目（如 =C:）和其余环境变量原样继承。
        if (!is_hub_credential(variable.substr(0, variable.find(L'='))))
        {
            environment.insert(environment.end(), variable.begin(), variable.end());
            environment.push_back(L'\0');
        }
    }
    if (environment.empty())
        environment.push_back(L'\0');
    environment.push_back(L'\0');
    return environment;
}

std::wstring quote_argument(const std::wstring &argument)
{
    // Windows 子进程用双引号分组。紧邻引号的反斜杠需要按命令行解析规则转义。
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

std::wstring wide_argument(const std::string &argument)
{
    if (argument.find('\0') != std::string::npos)
        throw AgentHubError("CLI argument contains a null character");

    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, argument.c_str(), -1, nullptr, 0);
    if (size == 0)
        throw AgentHubError("Cannot decode CLI argument", GetLastError());

    std::wstring decoded(size, L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, argument.c_str(), -1, decoded.data(), size) == 0)
        throw AgentHubError("Cannot decode CLI argument", GetLastError());
    decoded.pop_back();
    return decoded;
}

ScopedHandle open_temporary_file()
{
    wchar_t directory[MAX_PATH];
    const DWORD directory_length = GetTempPathW(MAX_PATH, directory);
    if (directory_length == 0)
        throw AgentHubError("Cannot locate temporary directory", GetLastError());
    if (directory_length >= MAX_PATH)
        throw AgentHubError("Temporary directory path is too long", ERROR_INSUFFICIENT_BUFFER);

    wchar_t path[MAX_PATH];
    if (GetTempFileNameW(directory, L"agh", 0, path) == 0)
        throw AgentHubError("Cannot create temporary file", GetLastError());

    // 子进程继承该句柄，最后一个句柄关闭时由系统删除文件。
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &security,
                              OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        const DWORD error = GetLastError();
        DeleteFileW(path);
        throw AgentHubError("Cannot open temporary file", error);
    }
    return ScopedHandle(file);
}

void rewind_file(HANDLE file)
{
    if (!SetFilePointerEx(file, LARGE_INTEGER{}, nullptr, FILE_BEGIN))
        throw AgentHubError("Cannot rewind CLI temporary file", GetLastError());
}

void write_input(HANDLE input, const std::string &text)
{
    for (std::size_t offset = 0; offset < text.size();)
    {
        const auto remaining = text.size() - offset;
        const DWORD size = static_cast<DWORD>(remaining > 4096 ? 4096 : remaining);
        DWORD written = 0;
        if (!WriteFile(input, text.data() + offset, size, &written, nullptr))
            throw AgentHubError("Cannot write CLI input", GetLastError());
        if (written == 0)
            throw AgentHubError("Cannot write CLI input: no bytes written");
        offset += written;
    }
    // 子进程继承文件当前位置，从开头读取完整的输入。
    rewind_file(input);
}

std::string read_output(HANDLE output)
{
    rewind_file(output);
    std::string text;
    char buffer[4096];
    DWORD count = 0;
    do
    {
        if (!ReadFile(output, buffer, sizeof(buffer), &count, nullptr))
            throw AgentHubError("Cannot read CLI output", GetLastError());
        text.append(buffer, count);
    } while (count != 0);
    return text;
}

constexpr std::size_t max_error_length = 2048;
}

std::string run_cli_process(const std::filesystem::path &executable,
                            const std::vector<std::string> &arguments,
                            const std::string &input, std::string *stderr_output,
                            const std::filesystem::path &working_directory)
{
    const std::string program = agent_hub_tool::path_to_utf8(executable.filename());
    std::wstring command = quote_argument(executable.native());
    for (const auto &argument : arguments)
    {
        command.push_back(L' ');
        command += quote_argument(wide_argument(argument));
    }

    // 用独立的临时文件重定向输入、答复和诊断，等待子进程时无需同时读取管道。
    const auto input_file = open_temporary_file();
    const auto output = open_temporary_file();
    const auto diagnostics = open_temporary_file();

    write_input(input_file.get(), input);

    // 只继承本次调用的标准流，避免并行 CLI 继承其他任务的临时文件。
    HANDLE inherited_handles[]{input_file.get(), output.get(), diagnostics.get()};
    SIZE_T attributes_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributes_size);
    if (attributes_size == 0)
        throw AgentHubError("Cannot size CLI process attributes", GetLastError());

    std::vector<unsigned char> attributes_storage(attributes_size);
    auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes_storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributes_size))
        throw AgentHubError("Cannot initialize CLI process attributes", GetLastError());
    const std::unique_ptr<void, DeleteAttributeListOnExit> attributes_cleanup(attributes);
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited_handles, sizeof(inherited_handles), nullptr, nullptr))
        throw AgentHubError("Cannot set CLI inherited handles", GetLastError());

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input_file.get();
    startup.StartupInfo.hStdOutput = output.get();
    startup.StartupInfo.hStdError = diagnostics.get();
    startup.lpAttributeList = attributes;

    auto environment = cli_environment();
    // 单独提供已经定位的可执行文件路径，避免系统重新搜索程序。
    const wchar_t *child_directory = working_directory.empty() ? nullptr : working_directory.c_str();
    PROCESS_INFORMATION process_info{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                        environment.data(), child_directory,
                        &startup.StartupInfo, &process_info))
        throw AgentHubError("Cannot start " + program, GetLastError());

    const ScopedHandle process(process_info.hProcess);
    const ScopedHandle thread(process_info.hThread);
    if (WaitForSingleObject(process.get(), INFINITE) != WAIT_OBJECT_0)
        throw AgentHubError("Cannot wait for " + program, GetLastError());

    DWORD exit_code = 0;
    if (!GetExitCodeProcess(process.get(), &exit_code))
        throw AgentHubError("Cannot read exit code for " + program, GetLastError());

    // Qoder 的文本模式有时把错误写到标准输出。退出码始终决定调用是否成功。
    if (exit_code != 0)
    {
        std::string error = read_output(diagnostics.get());
        if (agent_hub_tool::is_blank(error))
            error = read_output(output.get());
        agent_hub_tool::keep_tail(error, max_error_length);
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

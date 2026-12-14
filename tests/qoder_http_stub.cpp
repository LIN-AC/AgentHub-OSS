#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace
{
bool matches_environment(const char *name, std::string_view expected)
{
    const auto *value = std::getenv(name);
    return value && std::string_view(value) == expected;
}

bool has_synthetic_bearer(std::string_view prompt, char *const arguments[], char *const environment[])
{
    constexpr std::string_view prefix = "hub-fixture-bearer-";
    const auto contains_bearer = [prefix](char *const entries[]) {
        for (; *entries; ++entries)
        {
            if (std::string_view(*entries).find(prefix) != std::string_view::npos)
                return true;
        }
        return false;
    };
    return prompt.find(prefix) != std::string_view::npos || contains_bearer(arguments) ||
           contains_bearer(environment);
}

bool check_isolated_environment(const std::filesystem::path &control, const std::string &title)
{
    const bool admin_removed = std::getenv("AGENT_HUB_TOKEN") == nullptr;
    const bool config_removed = std::getenv("AGENT_HUB_CALLER_CONFIG") == nullptr;
    const bool login_preserved = matches_environment("QODER_API_KEY", "fixture-qoder-login");
    const bool proxy_preserved = matches_environment("HTTPS_PROXY", "http://127.0.0.1:9");
#ifdef _WIN32
    const auto *unicode = _wgetenv(L"AGENT_HUB_TEST_UNICODE");
    const bool unicode_preserved = unicode && std::wstring_view(unicode) == L"\u732b-\u20ac-\U0001f680";
#else
    const bool unicode_preserved = matches_environment("AGENT_HUB_TEST_UNICODE", u8"\u732b-\u20ac-\U0001f680");
#endif

    std::ofstream check(control / (title + ".environment"), std::ios::binary);
    check << "admin_removed=" << admin_removed << '\n'
          << "config_removed=" << config_removed << '\n'
          << "login_preserved=" << login_preserved << '\n'
          << "proxy_preserved=" << proxy_preserved << '\n'
          << "unicode_preserved=" << unicode_preserved << '\n';
    check.close();
    return check && admin_removed && config_removed && login_preserved && proxy_preserved && unicode_preserved;
}
}

int main(int argc, char *argv[], char *environment[])
{
#ifdef _WIN32
    const auto *control_directory = _wgetenv(L"AGENT_HUB_HTTP_TEST_CONTROL");
    const auto pid = _getpid();
#else
    const auto *control_directory = std::getenv("AGENT_HUB_HTTP_TEST_CONTROL");
    const auto pid = getpid();
#endif
    if (!control_directory)
        return 90;

    const std::string prompt(std::istreambuf_iterator<char>(std::cin), {});
    constexpr char prefix[] = "Task title\n";
    constexpr auto start = sizeof(prefix) - 1;
    const auto end = prompt.find('\n', start);
    if (prompt.compare(0, start, prefix) != 0 || end == std::string::npos)
        return 91;

    const auto title = prompt.substr(start, end - start);
    if (title.empty() || title.find_first_not_of("abcdefghijklmnopqrstuvwxyz-") != std::string::npos)
        return 92;
    const bool authorization_check = title.compare(0, 5, "auth-") == 0;
    if (authorization_check && has_synthetic_bearer(prompt, argv, environment))
    {
        std::cerr << "Synthetic bearer reached the CLI\n";
        return 26;
    }

    const std::filesystem::path control(control_directory);
    const std::string call = title + "." + std::to_string(pid);
    if (std::filesystem::exists(control / (title + ".capture-prompt")))
    {
        std::ofstream capture(control / (call + ".prompt"), std::ios::binary);
        capture << prompt;
        capture.close();
        if (!capture)
            return 95;
    }
    const auto staging = control / (call + ".recording");
    std::ofstream log(staging, std::ios::binary);
    log << std::filesystem::current_path().u8string() << '\n';
    for (int index = 1; index < argc; ++index)
        log << argv[index] << '\n';
    log.close();
    if (!log)
        return 93;
    std::filesystem::rename(staging, control / (call + ".started"));

    const auto release = control / (title + ".release");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!std::filesystem::exists(release) && !std::filesystem::exists(control / "abort") &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (!std::filesystem::exists(release))
        return 94;

    if (authorization_check && !check_isolated_environment(control, title))
    {
        std::cerr << "Synthetic child environment check failed\n";
        return 25;
    }
    if (std::filesystem::exists(control / (title + ".fail")))
    {
        std::cerr << "Synthetic Qoder failure for " << title << '\n';
        return 23;
    }
    std::cout << "Synthetic reply for " << title << '\n' << std::flush;
    return 0;
}

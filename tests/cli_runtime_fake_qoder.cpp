/**
 * @brief Qoder ACP 假 CLI：只覆盖握手、会话和轮次，用于验证追加能力保持关闭且不发送。
 *
 * 行为：
 *   initialize / session/new 正常应答，声明 _meta.qoder.promptQueueing=true；
 *   第一条 session/prompt 先发 agent_message_chunk，再发一条 session/request_permission 并记录运行时的决定，
 *   最后回 stopReason=end_turn。
 * 所有收发和环境检查写入 FAKE_CLI_LOG 指定的 JSON Lines 文件；追加调用若真的发出，会留下第二条 session/prompt。
 */

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace
{
std::ofstream log_file;

void log(const nlohmann::json &record)
{
    if (!log_file.is_open())
        return;
    log_file << record.dump() << "\n";
    log_file.flush();
}

bool has_environment(const char *name)
{
    const auto *value = std::getenv(name);
    return value != nullptr && *value != '\0';
}

void send(const nlohmann::json &message)
{
    log(nlohmann::json{{"dir", "out"}, {"msg", message}});
    std::cout << message.dump() << "\n" << std::flush;
}

int current_process_id()
{
#ifdef _WIN32
    return static_cast<int>(_getpid());
#else
    return static_cast<int>(getpid());
#endif
}
}

int main()
{
    const auto *log_path = std::getenv("FAKE_CLI_LOG");
    if (log_path != nullptr)
        log_file.open(log_path, std::ios::app);

    log(nlohmann::json{{"dir", "start"},
                       {"pid", current_process_id()},
                       {"env",
                        {{"AGENT_HUB_TOKEN", has_environment("AGENT_HUB_TOKEN")},
                         {"AGENT_HUB_CALLER_CONFIG", has_environment("AGENT_HUB_CALLER_CONFIG")}}}});

    const std::string session_id = "ses_fake_qoder";
    int prompt_count = 0;

    std::string line;
    while (std::getline(std::cin, line))
    {
        if (line.empty())
            continue;
        nlohmann::json message;
        try
        {
            message = nlohmann::json::parse(line);
        }
        catch (const nlohmann::json::exception &)
        {
            log(nlohmann::json{{"dir", "in-raw"}, {"line", line}});
            continue;
        }
        log(nlohmann::json{{"dir", "in"}, {"msg", message}});

        const auto method = message.contains("method") && message["method"].is_string()
                                ? message["method"].get<std::string>()
                                : std::string{};
        const auto id = message.contains("id") ? message["id"] : nlohmann::json();

        if (method == "initialize")
        {
            const auto *mode_environment = std::getenv("FAKE_QODER_MODE");
            const std::string mode = mode_environment != nullptr ? mode_environment : "accept";
            if (mode == "init-fail")
            {
                // 初始化失败时回调线程仍在跑：运行时必须先停回调再释放状态。
                for (int index = 0; index < 64; ++index)
                {
                    send(nlohmann::json{{"jsonrpc", "2.0"},
                                        {"method", "session/update"},
                                        {"params",
                                         {{"sessionId", session_id},
                                          {"update",
                                           {{"sessionUpdate", "agent_message_chunk"},
                                            {"content", {{"type", "text"}, {"text", "x"}}}}}}}});
                }
                send(nlohmann::json{{"jsonrpc", "2.0"},
                                    {"id", id},
                                    {"error", {{"code", -32603}, {"message", "initialize refused"}}}});
                continue;
            }
            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", id},
                                {"result",
                                 {{"protocolVersion", 1},
                                  {"agentInfo", {{"name", "fake-qoder"}, {"version", "0.0.1"}}},
                                  {"agentCapabilities",
                                   {{"loadSession", false},
                                    {"_meta", {{"qoder", {{"promptQueueing", true}}}}}}}}}});
            continue;
        }
        if (method == "session/new")
        {
            send(nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"sessionId", session_id}}}});
            continue;
        }
        if (method == "session/prompt")
        {
            ++prompt_count;
            log(nlohmann::json{{"dir", "prompt-count"}, {"count", prompt_count}});
            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"method", "session/update"},
                                {"params",
                                 {{"sessionId", session_id},
                                  {"update",
                                   {{"sessionUpdate", "agent_message_chunk"},
                                    {"content", {{"type", "text"}, {"text", "1\n"}}}}}}}});

            const int permission_id = 9001;
            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", permission_id},
                                {"method", "session/request_permission"},
                                {"params",
                                 {{"sessionId", session_id},
                                  {"toolCall", {{"toolCallId", "call_1"}, {"title", "write file"}}},
                                  {"options",
                                   nlohmann::json::array(
                                       {{{"optionId", "allow"}, {"name", "Allow"}, {"kind", "allow_once"}}})}}}});

            std::string reply_line;
            while (std::getline(std::cin, reply_line))
            {
                nlohmann::json reply;
                try
                {
                    reply = nlohmann::json::parse(reply_line);
                }
                catch (const nlohmann::json::exception &)
                {
                    continue;
                }
                log(nlohmann::json{{"dir", "in"}, {"msg", reply}});
                if (reply.contains("id") && reply["id"].is_number_integer() &&
                    reply["id"].get<int>() == permission_id)
                {
                    log(nlohmann::json{{"dir", "permission-decision"}, {"msg", reply}});
                    break;
                }
            }

            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", id},
                                {"result", {{"stopReason", "end_turn"}}}});
            continue;
        }

        if (message.contains("id") && !id.is_null())
            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", id},
                                {"error", {{"code", -32601}, {"message", "method not found"}}}});
    }

    log(nlohmann::json{{"dir", "exit"}, {"prompt_count", prompt_count}});
    return 0;
}

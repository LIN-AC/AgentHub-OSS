/**
 * @brief Codex app-server 假 CLI：只覆盖本轮追加能力的协议面，不调用模型。
 *
 * 行为由环境变量 FAKE_CODEX_MODE 选择：
 *   accept           turn/steer 回 result，并把追加正文回显成同一轮的输出后结束该轮
 *   reject           turn/steer 回 JSON-RPC 错误
 *   hang             turn/steer 不回执
 *   exit             收到 turn/steer 立即退出
 *   approval         先发一条审批请求并记录运行时的决定，再回 turn/steer 的 result
 *   malformed        turn/steer 回既没有 result 也没有 error 的回执
 *   no-turn-id       turn/steer 回不带 turnId 的 result
 *   wrong-turn-id    turn/steer 回的 turnId 与请求的轮次不同
 *   error-not-object turn/steer 回的 error 不是对象
 *   error-no-code    turn/steer 回的 error 缺少整数 code
 *   error-and-result turn/steer 的回执同时带 error 和 result
 *   completed-first  turn/start 的回执晚于 turn/completed，随后 turn/steer 被拒绝
 *   init-fail        先发若干通知让回调在跑，再让 initialize 失败
 *   hub-completed    同 accept，轮次终态包含 status=completed
 *   hub-failed       同 accept，轮次终态包含 status=failed 和错误
 * 设置 FAKE_CODEX_STEER_RELEASE 时，正常追加回执等到指定文件出现后再发出。
 * 所有收发和环境检查写入 FAKE_CLI_LOG 指定的 JSON Lines 文件。
 */

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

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

void send_notification(const std::string &method, const nlohmann::json &params)
{
    send(nlohmann::json{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}});
}

std::string input_text(const nlohmann::json &params)
{
    if (!params.contains("input") || !params["input"].is_array())
        return {};
    std::string text;
    for (const auto &item : params["input"])
    {
        if (item.contains("text") && item["text"].is_string())
            text += item["text"].get<std::string>();
    }
    return text;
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

    const auto *mode_environment = std::getenv("FAKE_CODEX_MODE");
    const std::string mode = mode_environment != nullptr ? mode_environment : "accept";

    log(nlohmann::json{{"dir", "start"},
                       {"pid", current_process_id()},
                       {"mode", mode},
                       {"env",
                        {{"AGENT_HUB_TOKEN", has_environment("AGENT_HUB_TOKEN")},
                         {"AGENT_HUB_CALLER_CONFIG", has_environment("AGENT_HUB_CALLER_CONFIG")}}}});

    const std::string thread_id = "thr_fake";
    const std::string turn_id = "turn_fake";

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
        const auto params = message.contains("params") ? message["params"] : nlohmann::json::object();

        if (method == "initialize")
        {
            if (mode == "init-fail")
            {
                // 初始化失败时回调线程仍在跑：运行时必须先停回调再释放状态。
                for (int index = 0; index < 64; ++index)
                {
                    send_notification("turn/started",
                                      nlohmann::json{{"threadId", thread_id},
                                                     {"turn", {{"id", turn_id}}}});
                    send_notification("item/agentMessage/delta",
                                      nlohmann::json{{"threadId", thread_id},
                                                     {"turnId", turn_id},
                                                     {"itemId", "item_1"},
                                                     {"delta", "x"}});
                }
                send(nlohmann::json{{"jsonrpc", "2.0"},
                                    {"id", id},
                                    {"error", {{"code", -32603}, {"message", "initialize refused"}}}});
                continue;
            }
            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", id},
                                {"result",
                                 {{"userAgent", "fake-codex/0.0.1"},
                                  {"codexHome", "."},
                                  {"platformFamily", "windows"},
                                  {"platformOs", "windows"}}}});
            continue;
        }
        if (method == "initialized")
            continue;
        if (method == "thread/start")
        {
            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", id},
                                {"result", {{"thread", {{"id", thread_id}}}}}});
            continue;
        }
        if (method == "turn/start")
        {
            send_notification("turn/started",
                              nlohmann::json{{"threadId", thread_id}, {"turn", {{"id", turn_id}}}});
            send_notification("item/agentMessage/delta",
                              nlohmann::json{{"threadId", thread_id},
                                             {"turnId", turn_id},
                                             {"itemId", "item_1"},
                                             {"delta", "1\n2\n"}});
            if (mode == "completed-first")
            {
                // 轮次在启动回执到达前就已经结束。
                send_notification("turn/completed",
                                  nlohmann::json{{"threadId", thread_id}, {"turn", {{"id", turn_id}}}});
            }
            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", id},
                                {"result", {{"turn", {{"id", turn_id}}}}}});
            continue;
        }
        if (method == "turn/steer")
        {
            if (mode == "malformed")
            {
                send(nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}});
                continue;
            }
            if (mode == "no-turn-id")
            {
                send(nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"result", nlohmann::json::object()}});
                continue;
            }
            if (mode == "wrong-turn-id")
            {
                send(nlohmann::json{{"jsonrpc", "2.0"},
                                    {"id", id},
                                    {"result", {{"turnId", "turn_other"}}}});
                continue;
            }
            if (mode == "error-not-object")
            {
                send(nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"error", "boom"}});
                continue;
            }
            if (mode == "error-no-code")
            {
                send(nlohmann::json{{"jsonrpc", "2.0"},
                                    {"id", id},
                                    {"error", {{"message", "no code here"}}}});
                continue;
            }
            if (mode == "error-and-result")
            {
                send(nlohmann::json{{"jsonrpc", "2.0"},
                                    {"id", id},
                                    {"error", {{"code", -32600}, {"message", "conflict"}}},
                                    {"result", {{"turnId", turn_id}}}});
                continue;
            }
            if (mode == "completed-first")
            {
                send(nlohmann::json{{"jsonrpc", "2.0"},
                                    {"id", id},
                                    {"error", {{"code", -32600}, {"message", "no active turn to steer"}}}});
                continue;
            }
            if (mode == "reject")
            {
                send(nlohmann::json{{"jsonrpc", "2.0"},
                                    {"id", id},
                                    {"error", {{"code", -32600}, {"message", "no active turn to steer"}}}});
                continue;
            }
            if (mode == "hang")
            {
                log(nlohmann::json{{"dir", "note"}, {"text", "turn/steer received, no reply"}});
                // 保持进程存活直到父进程关闭标准输入。
                while (std::getline(std::cin, line))
                    log(nlohmann::json{{"dir", "in-while-hanging"}, {"line", line}});
                break;
            }
            if (mode == "exit")
            {
                log(nlohmann::json{{"dir", "note"}, {"text", "turn/steer received, exiting"}});
                log_file.close();
                std::exit(3);
            }
            if (mode == "approval")
            {
                const int approval_id = 9001;
                send(nlohmann::json{{"jsonrpc", "2.0"},
                                    {"id", approval_id},
                                    {"method", "item/commandExecution/requestApproval"},
                                    {"params",
                                     {{"threadId", thread_id},
                                      {"turnId", turn_id},
                                      {"itemId", "item_1"},
                                      {"command", "echo hi"}}}});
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
                        reply["id"].get<int>() == approval_id)
                    {
                        log(nlohmann::json{{"dir", "approval-decision"}, {"msg", reply}});
                        break;
                    }
                }
            }

            if (const auto *release = std::getenv("FAKE_CODEX_STEER_RELEASE"); release && *release)
            {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
                while (!std::ifstream(release).good())
                {
                    if (std::chrono::steady_clock::now() >= deadline)
                        return 4;
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                }
            }
            send(nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"turnId", turn_id}}}});
            send_notification("item/agentMessage/delta",
                              nlohmann::json{{"threadId", thread_id},
                                             {"turnId", turn_id},
                                             {"itemId", "item_1"},
                                             {"delta", input_text(params)}});
            nlohmann::json turn{{"id", turn_id}};
            if (mode == "hub-completed")
                turn["status"] = "completed";
            else if (mode == "hub-failed")
            {
                turn["status"] = "failed";
                turn["error"] = {{"message", "synthetic Codex turn failure"}};
            }
            send_notification("turn/completed",
                              nlohmann::json{{"threadId", thread_id}, {"turn", turn}});
            continue;
        }

        if (message.contains("id") && !id.is_null())
            send(nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", id},
                                {"error", {{"code", -32601}, {"message", "method not found"}}}});
    }

    log(nlohmann::json{{"dir", "exit"}});
    return 0;
}

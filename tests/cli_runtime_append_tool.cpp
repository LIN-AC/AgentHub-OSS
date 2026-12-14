/**
 * @brief 独立的 CLI Runtime 消息追加验收工具。
 *
 * 只调用本轮新增的 Runtime 代码，不进入 agent_hub，也不接触数据库、调度或现有一次性 CLI 调用链。
 * 用法：cli_runtime_append_tool <codex|qoder|opencode> <append-current-turn|append-next-turn|bind-only>
 *        --workspace <绝对目录> [--cli <可执行文件>] [--model <模型>] [--provider <id>] [--port <端口>]
 *        [--count <数字个数>] [--marker <标记>] [--timeout-ms <毫秒>] [--wait-ms <毫秒>]
 * 输出：单个 JSON 对象，包含发送、CLI 受理和实际执行三类证据。
 * 退出码：0 表示工具跑完（与追加结果无关），2 表示参数错误，3 表示运行时构造或轮次启动失败。
 */

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent_hub_error.hpp"
#include "cli_runtime.hpp"
#include "codex_app_server_runtime.hpp"
#include "opencode_session_runtime.hpp"
#include "qoder_acp_runtime.hpp"

namespace
{
struct Arguments
{
    std::string platform;
    std::string mode;
    std::filesystem::path workspace;
    std::filesystem::path cli;
    std::string model;
    std::string provider;
    std::uint16_t port = 4096;
    int count = 120;
    std::string marker;
    std::chrono::milliseconds timeout{30000};
    std::chrono::milliseconds wait{120000};
};

std::string random_marker()
{
    std::random_device device;
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "MARKER2-%08x", static_cast<unsigned>(device()));
    return buffer;
}

bool parse_arguments(int argc, char **argv, Arguments &args, std::string &error)
{
    if (argc < 3)
    {
        error = "usage: cli_runtime_append_tool <codex|qoder|opencode> "
                "<append-current-turn|append-next-turn|bind-only> --workspace <dir> [options]";
        return false;
    }
    args.platform = argv[1];
    args.mode = argv[2];
    args.marker = random_marker();

    for (int index = 3; index < argc; ++index)
    {
        const std::string option = argv[index];
        const auto next = [&]() -> std::string {
            if (index + 1 >= argc)
                return {};
            return argv[++index];
        };
        if (option == "--workspace")
            args.workspace = next();
        else if (option == "--cli")
            args.cli = next();
        else if (option == "--model")
            args.model = next();
        else if (option == "--provider")
            args.provider = next();
        else if (option == "--port")
            args.port = static_cast<std::uint16_t>(std::stoul(next()));
        else if (option == "--count")
            args.count = std::atoi(next().c_str());
        else if (option == "--marker")
            args.marker = next();
        else if (option == "--timeout-ms")
            args.timeout = std::chrono::milliseconds(std::stoll(next()));
        else if (option == "--wait-ms")
            args.wait = std::chrono::milliseconds(std::stoll(next()));
        else
        {
            error = "unknown option: " + option;
            return false;
        }
    }

    if (args.workspace.empty())
    {
        error = "--workspace is required";
        return false;
    }
    if (args.mode != "append-current-turn" && args.mode != "append-next-turn" && args.mode != "bind-only")
    {
        error = "unknown mode: " + args.mode;
        return false;
    }
    if (args.platform != "codex" && args.platform != "qoder" && args.platform != "opencode")
    {
        error = "unknown platform: " + args.platform;
        return false;
    }
    return true;
}

MessageIntent intent_of(const Arguments &args)
{
    return args.mode == "append-next-turn" ? MessageIntent::QueueForNextTurn
                                           : MessageIntent::AppendToCurrentTurn;
}

std::string first_prompt(const Arguments &args)
{
    return "不要使用任何工具，也不要读写文件。请逐行输出 1 到 " + std::to_string(args.count) +
           " 的整数，每行一个数字，数字之间不要有其他文字。全部输出完毕后，在最后一行写 TURN1-DONE。";
}

std::string append_body(const Arguments &args)
{
    if (intent_of(args) == MessageIntent::AppendToCurrentTurn)
        return "补充当前这一轮：继续完成剩余数字，全部输出后追加一行，内容为 " + args.marker +
               "。不要使用任何工具。";
    return "这是排入下一轮的消息：只回复一行，内容为 " + args.marker + "。不要使用任何工具。";
}

bool contains(const std::string &text, const std::string &needle)
{
    return text.find(needle) != std::string::npos;
}

nlohmann::json run_codex(const Arguments &args)
{
    CodexAppServerRuntime::Options options;
    options.executable = args.cli;
    options.workspace = args.workspace;
    options.model = args.model;
    options.timeout = args.timeout;
    CodexAppServerRuntime runtime(std::move(options));

    nlohmann::json report{{"platform", "codex"},
                          {"mode", args.mode},
                          {"cli_version", runtime.server_version()},
                          {"pid", runtime.process_id()},
                          {"native", {{"thread_id", runtime.thread_id()}}}};

    if (args.mode == "bind-only")
        return report;

    const auto turn_id = runtime.start_turn(first_prompt(args));
    const bool in_flight = runtime.wait_for_agent_output(args.timeout);
    report["native"]["turn_id"] = turn_id;
    report["in_flight"] = {{"observed", in_flight}, {"detail", "item/agentMessage/delta"}};

    const auto started = std::chrono::steady_clock::now();
    const auto outcome = runtime.append_message(append_body(args), intent_of(args));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    report["append"] = {{"intent", message_intent_name(intent_of(args))},
                        {"outcome", append_outcome_name(outcome)},
                        {"evidence", runtime.last_append_evidence()},
                        {"elapsed_ms", elapsed.count()}};

    const bool completed = runtime.wait_for_turn_completion(args.wait);
    const auto text = runtime.agent_text();
    report["execution"] = {{"turn_completed_observed", completed},
                           {"turn_started_count", runtime.turn_started_count()},
                           {"turn_completed_count", runtime.turn_completed_count()},
                           {"active_turn_id_after", runtime.active_turn_id()},
                           {"marker_in_agent_text", contains(text, args.marker)},
                           {"turn1_done_in_agent_text", contains(text, "TURN1-DONE")},
                           {"last_turn_error", runtime.last_turn_error()}};
    return report;
}

nlohmann::json run_qoder(const Arguments &args)
{
    QoderAcpRuntime::Options options;
    options.executable = args.cli;
    options.workspace = args.workspace;
    options.model = args.model;
    options.timeout = args.timeout;
    QoderAcpRuntime runtime(std::move(options));

    nlohmann::json report{{"platform", "qoder"},
                          {"mode", args.mode},
                          {"cli_version", runtime.agent_version()},
                          {"pid", runtime.process_id()},
                          {"declared_prompt_queueing", runtime.declared_prompt_queueing()},
                          {"native", {{"session_id", runtime.session_id()}}}};

    if (args.mode == "bind-only")
        return report;

    runtime.start_turn(first_prompt(args));
    const bool in_flight = runtime.wait_for_agent_output(args.timeout);
    report["in_flight"] = {{"observed", in_flight}, {"detail", "session/update agent_message_chunk"}};

    const auto started = std::chrono::steady_clock::now();
    const auto outcome = runtime.append_message(append_body(args), intent_of(args));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    report["append"] = {{"intent", message_intent_name(intent_of(args))},
                        {"outcome", append_outcome_name(outcome)},
                        {"evidence", runtime.last_append_evidence()},
                        {"elapsed_ms", elapsed.count()}};

    std::string stop_reason;
    const auto deadline = std::chrono::steady_clock::now() + args.wait;
    while (stop_reason.empty() && std::chrono::steady_clock::now() < deadline)
    {
        stop_reason = runtime.take_turn_result();
        if (stop_reason.empty())
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    const auto text = runtime.agent_text();
    report["execution"] = {{"first_turn_stop_reason", stop_reason},
                           {"marker_in_agent_text", contains(text, args.marker)},
                           {"turn1_done_in_agent_text", contains(text, "TURN1-DONE")}};
    return report;
}

nlohmann::json run_opencode(const Arguments &args)
{
    OpenCodeSessionRuntime::Options options;
    options.executable = args.cli;
    options.workspace = args.workspace;
    options.model = args.model;
    options.provider = args.provider;
    options.port = args.port;
    options.timeout = args.timeout;
    OpenCodeSessionRuntime runtime(std::move(options));

    nlohmann::json report{{"platform", "opencode"},
                          {"mode", args.mode},
                          {"cli_version", runtime.server_version()},
                          {"pid", runtime.process_id()},
                          {"server_pid", runtime.server_process_id()},
                          {"native", {{"session_id", runtime.session_id()}}}};

    if (args.mode == "bind-only")
        return report;

    const auto first_inbox_id = runtime.start_turn(first_prompt(args));
    report["native"]["first_inbox_id"] = first_inbox_id;

    bool in_flight = false;
    std::string in_flight_detail = "no streaming assistant message";
    const auto in_flight_deadline = std::chrono::steady_clock::now() + args.timeout;
    while (std::chrono::steady_clock::now() < in_flight_deadline)
    {
        const auto messages = runtime.assistant_messages();
        for (const auto &message : messages)
        {
            if (!message.completed && !message.text.empty())
            {
                in_flight = true;
                in_flight_detail = "assistant message streaming, text length " +
                                   std::to_string(message.text.size());
                break;
            }
        }
        if (in_flight)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    report["in_flight"] = {{"observed", in_flight}, {"detail", in_flight_detail}};

    const auto started = std::chrono::steady_clock::now();
    const auto outcome = runtime.append_message(append_body(args), intent_of(args));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    report["append"] = {{"intent", message_intent_name(intent_of(args))},
                        {"outcome", append_outcome_name(outcome)},
                        {"evidence", runtime.last_append_evidence()},
                        {"elapsed_ms", elapsed.count()}};

    // 追加之后只做取证；取证失败不能掩盖追加结果本身。
    nlohmann::json inbox_after_append = nlohmann::json::array();
    std::string evidence_error;
    try
    {
        inbox_after_append = runtime.queued_inbox_ids();
    }
    catch (const std::exception &error)
    {
        evidence_error = error.what();
    }

    bool marker_seen = false;
    bool turn1_done = false;
    bool marker_in_first = false;
    std::size_t message_count = 0;
    std::size_t marker_index = 0;
    const auto deadline = std::chrono::steady_clock::now() + args.wait;
    while (evidence_error.empty() && std::chrono::steady_clock::now() < deadline)
    {
        std::vector<OpenCodeSessionRuntime::AssistantMessage> messages;
        try
        {
            messages = runtime.assistant_messages();
        }
        catch (const std::exception &error)
        {
            evidence_error = error.what();
            break;
        }
        message_count = messages.size();
        if (!messages.empty())
        {
            turn1_done = contains(messages.front().text, "TURN1-DONE");
            marker_in_first = contains(messages.front().text, args.marker);
        }
        for (std::size_t index = 0; index < messages.size(); ++index)
        {
            if (messages[index].completed && contains(messages[index].text, args.marker))
            {
                marker_seen = true;
                marker_index = index;
                break;
            }
        }
        if (marker_seen)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    report["execution"] = {{"inbox_ids_after_append", inbox_after_append},
                           {"assistant_messages", message_count},
                           {"turn1_done_in_first_message", turn1_done},
                           {"marker_in_first_message", marker_in_first},
                           {"marker_seen", marker_seen},
                           {"marker_message_index", marker_index},
                           {"evidence_error", evidence_error}};
    return report;
}
}

int main(int argc, char **argv)
{
    Arguments args;
    std::string error;
    if (!parse_arguments(argc, argv, args, error))
    {
        std::cout << nlohmann::json{{"error", error}}.dump() << std::endl;
        return 2;
    }

    try
    {
        nlohmann::json report;
        if (args.platform == "codex")
            report = run_codex(args);
        else if (args.platform == "qoder")
            report = run_qoder(args);
        else
            report = run_opencode(args);
        std::cout << report.dump() << std::endl;
        return 0;
    }
    catch (const std::exception &failure)
    {
        std::cout << nlohmann::json{{"platform", args.platform},
                                    {"mode", args.mode},
                                    {"error", failure.what()}}
                         .dump()
                  << std::endl;
        return 3;
    }
}

#ifndef TASK_HTTP_JSON_HPP
#define TASK_HTTP_JSON_HPP

#include <optional>
#include <string>
#include <string_view>

#include "task.hpp"

// HTTP 任务字段解析和 JSON 字符串编码。
std::optional<Task> parse_task_json(std::string_view body);
std::string quote_json_string(std::string_view text);

#endif

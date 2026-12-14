#include "task_http_json.hpp"
#include "agent_hub_tool.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <unordered_set>
#include <utility>

namespace
{
struct InvalidJson {};

constexpr std::size_t max_task_input_json_depth = 999;

bool is_json_space(char value)
{
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

bool is_digit(char value)
{
    return value >= '0' && value <= '9';
}

// 返回一个有效 UTF-8 字符的字节数，无效序列返回 0。
std::size_t utf8_length(std::string_view text, std::size_t position)
{
    const auto lead = static_cast<unsigned char>(text[position]);
    if (lead < 0x80)
        return 1;

    std::size_t count;
    char32_t code;
    char32_t minimum;
    if (lead >= 0xc2 && lead <= 0xdf)
    {
        count = 2;
        code = lead & 0x1f;
        minimum = 0x80;
    }
    else if (lead >= 0xe0 && lead <= 0xef)
    {
        count = 3;
        code = lead & 0x0f;
        minimum = 0x800;
    }
    else if (lead >= 0xf0 && lead <= 0xf4)
    {
        count = 4;
        code = lead & 0x07;
        minimum = 0x10000;
    }
    else
    {
        return 0;
    }

    if (count > text.size() - position)
        return 0;
    for (std::size_t i = 1; i < count; ++i)
    {
        const auto byte = static_cast<unsigned char>(text[position + i]);
        if ((byte & 0xc0) != 0x80)
            return 0;
        code = (code << 6) | (byte & 0x3f);
    }
    if (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
        return 0;
    return count;
}

void append_utf8(std::string &text, char32_t code)
{
    if (code < 0x80)
    {
        text += static_cast<char>(code);
        return;
    }
    if (code < 0x800)
    {
        text += static_cast<char>(0xc0 | (code >> 6));
    }
    else
    {
        if (code < 0x10000)
        {
            text += static_cast<char>(0xe0 | (code >> 12));
        }
        else
        {
            text += static_cast<char>(0xf0 | (code >> 18));
            text += static_cast<char>(0x80 | ((code >> 12) & 0x3f));
        }
        text += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
    }
    text += static_cast<char>(0x80 | (code & 0x3f));
}

class JsonReader
{
public:
    explicit JsonReader(std::string_view input) : input_(input) {}

    void skip_space()
    {
        while (is_json_space(peek()))
            ++position_;
    }

    char peek() const { return done() ? '\0' : input_[position_]; }
    bool done() const { return position_ == input_.size(); }
    std::size_t position() const { return position_; }

    bool consume(char value)
    {
        if (done() || input_[position_] != value)
            return false;
        ++position_;
        return true;
    }

    void require(char value)
    {
        if (!consume(value))
            throw InvalidJson{};
    }

    bool consume_null() { return consume_literal("null"); }

    std::string read_string()
    {
        require('"');
        std::string decoded;
        while (!consume('"'))
        {
            if (static_cast<unsigned char>(peek()) < 0x20)
                throw InvalidJson{};
            if (consume('\\'))
            {
                switch (peek())
                {
                    case '"': decoded += '"'; break;
                    case '\\': decoded += '\\'; break;
                    case '/': decoded += '/'; break;
                    case 'b': decoded += '\b'; break;
                    case 'f': decoded += '\f'; break;
                    case 'n': decoded += '\n'; break;
                    case 'r': decoded += '\r'; break;
                    case 't': decoded += '\t'; break;
                    case 'u': append_utf8(decoded, read_unicode()); continue;
                    default: throw InvalidJson{};
                }
                ++position_;
            }
            else
            {
                const auto count = utf8_length(input_, position_);
                if (count == 0)
                    throw InvalidJson{};
                decoded.append(input_.substr(position_, count));
                position_ += count;
            }
        }
        return decoded;
    }

    std::int64_t read_integer()
    {
        const auto number = read_number();
        std::int64_t value;
        const auto end = number.data() + number.size();
        const auto conversion = std::from_chars(number.data(), end, value);
        if (conversion.ec != std::errc{} || conversion.ptr != end)
            throw InvalidJson{};
        return value;
    }

    std::string read_input_json(bool reject_duplicate_fields)
    {
        if (peek() != '{' && peek() != '[')
            throw InvalidJson{};
        std::string compact;
        append_value(compact, 0, max_task_input_json_depth, reject_duplicate_fields);
        return compact;
    }

    std::string_view read_raw_value()
    {
        skip_space();
        const auto start = position_;
        std::string ignored;
        // 扫描信封时保留 params 的原文，深度留出批次的外层容器。
        append_value(ignored, 0, max_task_input_json_depth + 4, false);
        return input_.substr(start, position_ - start);
    }

private:
    std::string_view input_;
    std::size_t position_ = 0;

    bool consume_literal(std::string_view literal)
    {
        if (input_.substr(position_, literal.size()) != literal)
            return false;
        position_ += literal.size();
        return true;
    }

    char32_t read_hex_quad()
    {
        char32_t value = 0;
        for (int i = 0; i < 4; ++i)
        {
            const char digit = peek();
            value <<= 4;
            if (is_digit(digit))
                value |= digit - '0';
            else if (digit >= 'a' && digit <= 'f')
                value |= digit - 'a' + 10;
            else if (digit >= 'A' && digit <= 'F')
                value |= digit - 'A' + 10;
            else
                throw InvalidJson{};
            ++position_;
        }
        return value;
    }

    char32_t read_unicode()
    {
        require('u');
        const auto high = read_hex_quad();
        if (high < 0xd800 || high > 0xdfff)
            return high;
        if (high >= 0xdc00)
            throw InvalidJson{};

        require('\\');
        require('u');
        const auto low = read_hex_quad();
        if (low < 0xdc00 || low > 0xdfff)
            throw InvalidJson{};
        return 0x10000 + ((high - 0xd800) << 10) + (low - 0xdc00);
    }

    void require_digits()
    {
        if (!is_digit(peek()))
            throw InvalidJson{};
        do
            ++position_;
        while (is_digit(peek()));
    }

    std::string_view read_number()
    {
        const auto start = position_;
        consume('-');
        if (consume('0'))
        {
            if (is_digit(peek()))
                throw InvalidJson{};
        }
        else
        {
            require_digits();
        }
        if (consume('.'))
            require_digits();
        if (consume('e') || consume('E'))
        {
            if (!consume('+'))
                consume('-');
            require_digits();
        }
        return input_.substr(start, position_ - start);
    }

    std::string append_string(std::string &compact)
    {
        const auto start = position_;
        auto decoded = read_string();
        compact.append(input_.substr(start, position_ - start));
        return decoded;
    }

    void append_value(std::string &compact, std::size_t depth, std::size_t max_depth, bool reject_duplicate_fields)
    {
        skip_space();
        const char first = peek();
        if (first == '{' || first == '[')
        {
            if (depth >= max_depth)
                throw InvalidJson{};
            const char closing = first == '{' ? '}' : ']';
            ++position_;
            compact += first;
            skip_space();
            if (!consume(closing))
            {
                std::unordered_set<std::string> seen;
                do
                {
                    if (first == '{')
                    {
                        skip_space();
                        auto name = append_string(compact);
                        if (reject_duplicate_fields && !seen.insert(std::move(name)).second)
                            throw InvalidJson{};
                        skip_space();
                        require(':');
                        compact += ':';
                    }
                    append_value(compact, depth + 1, max_depth, reject_duplicate_fields);
                    skip_space();
                    if (!consume(','))
                        break;
                    compact += ',';
                } while (true);
                require(closing);
            }
            compact += closing;
        }
        else if (first == '"')
        {
            append_string(compact);
        }
        else
        {
            const auto start = position_;
            if (!consume_null() && !consume_literal("true") && !consume_literal("false"))
                read_number();
            compact.append(input_.substr(start, position_ - start));
        }
    }
};

template <typename ReadMember>
void read_object(JsonReader &reader, const ReadMember &read_member)
{
    reader.skip_space();
    reader.require('{');
    reader.skip_space();
    if (reader.consume('}'))
        return;
    do
    {
        reader.skip_space();
        const auto name = reader.read_string();
        reader.skip_space();
        reader.require(':');
        reader.skip_space();
        read_member(name);
        reader.skip_space();
    } while (reader.consume(','));
    reader.require('}');
}

template <typename ReadElement>
void read_array(JsonReader &reader, const ReadElement &read_element)
{
    reader.require('[');
    reader.skip_space();
    if (reader.consume(']'))
        return;
    do
    {
        reader.skip_space();
        read_element();
        reader.skip_space();
    } while (reader.consume(','));
    reader.require(']');
}

Task read_task(JsonReader &reader, TaskBatchEntry *batch_entry = nullptr)
{
    Task task;
    task.set_input_json("{}");
    std::unordered_set<std::string> seen;
    read_object(reader, [&](const std::string &name) {
        if (!seen.insert(name).second)
            throw InvalidJson{};
        if (batch_entry && name == "key")
            batch_entry->key = reader.read_string();
        else if (batch_entry && name == "depends_on")
            read_array(reader, [&] { batch_entry->depends_on.push_back(reader.read_string()); });
        else if (name == "title")
            task.set_title(reader.read_string());
        else if (name == "instruction")
            task.set_instruction(reader.read_string());
        else if (name == "input_json")
        {
            if (!reader.consume_null())
                task.set_input_json(reader.read_input_json(batch_entry != nullptr));
        }
        else if (name == "assigned_to" || name == "agent_session_id" || (!batch_entry && name == "parent_task_id"))
        {
            if (name != "assigned_to" && reader.consume_null())
                return;
            const auto id = reader.read_integer();
            if (id < 0 || (id == 0 && name != "parent_task_id"))
                throw InvalidJson{};
            if (name == "agent_session_id")
                task.set_agent_session_id(id);
            else if (id > std::numeric_limits<int>::max())
                throw InvalidJson{};
            else if (name == "assigned_to")
                task.set_assigned_to(static_cast<int>(id));
            else
                task.set_parent_task_id(static_cast<int>(id));
        }
        else
            throw InvalidJson{};
    });
    if (!task.get_assigned_to() || !agent_hub_tool::has_text(task.get_title()) || !agent_hub_tool::has_text(task.get_instruction()))
        throw InvalidJson{};
    return task;
}
}

std::optional<Task> parse_task_json(std::string_view body)
{
    try
    {
        JsonReader reader(body);
        auto task = read_task(reader);
        reader.skip_space();
        if (!reader.done())
            return std::nullopt;
        return task;
    }
    catch (const InvalidJson &)
    {
        return std::nullopt;
    }
}

std::optional<DagRpcEnvelope> inspect_dag_rpc_envelope(std::string_view body)
{
    try
    {
        if (body.substr(0, 3) == "\xef\xbb\xbf")
            body.remove_prefix(3);
        JsonReader reader(body);
        reader.skip_space();
        if (reader.peek() != '{')
            return std::nullopt;

        DagRpcEnvelope result;
        std::unordered_set<std::string> seen;
        bool dag_method = false;
        read_object(reader, [&](const std::string &name) {
            const bool unique = seen.insert(name).second;
            if (!unique)
                result.duplicate_fields = true;
            if (name == "method" && reader.peek() == '"')
            {
                if (reader.read_string() == "task.submitDag")
                    dag_method = true;
                return;
            }
            if (name == "jsonrpc" && reader.peek() == '"')
            {
                result.version_valid = reader.read_string() == "2.0";
                return;
            }
            const auto raw = reader.read_raw_value();
            if (name == "id")
                result.id = unique ? raw : std::string_view{};
            else if (name == "params")
                result.params = raw;
        });
        reader.skip_space();
        if (!dag_method || !reader.done())
            return std::nullopt;
        return result;
    }
    catch (const InvalidJson &)
    {
        return std::nullopt;
    }
}

std::optional<DagRpcParams> parse_dag_rpc_params(std::string_view params)
{
    try
    {
        JsonReader reader(params);
        DagRpcParams result;
        read_object(reader, [&](const std::string &name) {
            if (name == "tasks" && result.raw_tasks.empty())
            {
                const auto start = reader.position();
                read_array(reader, [&] {
                    TaskBatchEntry entry;
                    entry.task = read_task(reader, &entry);
                    result.tasks.push_back(std::move(entry));
                });
                result.raw_tasks = params.substr(start, reader.position() - start);
            }
            else if (name == "idempotency_key" && !result.idempotency_key)
            {
                auto key = reader.read_string();
                if (key.empty() || key.size() > 128 ||
                    std::any_of(key.begin(), key.end(), [](unsigned char byte) { return byte > 0x7f; }))
                    throw InvalidJson{};
                result.idempotency_key = std::move(key);
            }
            else if (name == "idempotency_scope" && !result.probe_scope && !result.idempotency_scope)
            {
                result.probe_scope = reader.consume_null();
                if (!result.probe_scope)
                {
                    auto scope = reader.read_string();
                    if (scope.empty() || scope.size() > 52)
                        throw InvalidJson{};
                    result.idempotency_scope = std::move(scope);
                }
            }
            else
                throw InvalidJson{};
        });
        reader.skip_space();
        if (!reader.done() || result.tasks.empty() ||
            ((result.probe_scope || result.idempotency_scope) && !result.idempotency_key))
            return std::nullopt;
        return result;
    }
    catch (const InvalidJson &)
    {
        return std::nullopt;
    }
}

std::string quote_json_string(std::string_view text)
{
    constexpr char hex[] = "0123456789abcdef";
    std::string quoted = "\"";
    for (std::size_t position = 0; position < text.size();)
    {
        const auto byte = static_cast<unsigned char>(text[position]);
        if (byte == '"' || byte == '\\')
        {
            quoted += '\\';
            quoted += text[position++];
        }
        else if (byte < 0x20)
        {
            quoted += "\\u00";
            quoted += hex[byte >> 4];
            quoted += hex[byte & 0x0f];
            ++position;
        }
        else if (const auto count = utf8_length(text, position); count != 0)
        {
            quoted.append(text.substr(position, count));
            position += count;
        }
        else
        {
            // 外部 CLI 输出可能含有无效字节，确保响应仍是有效 JSON。
            quoted += "\\ufffd";
            ++position;
        }
    }
    quoted += '"';
    return quoted;
}

std::string_view task_status_name(TaskStatus status)
{
    switch (status)
    {
    case TaskStatus::PENDING: return "PENDING";
    case TaskStatus::RUNNING: return "RUNNING";
    case TaskStatus::FINISHED: return "FINISHED";
    case TaskStatus::FAILED: return "FAILED";
    }
    return "UNKNOWN";
}

std::string replace_invalid_json_utf8(std::string_view text)
{
    std::string valid;
    valid.reserve(text.size());
    for (std::size_t position = 0; position < text.size();)
    {
        const auto count = utf8_length(text, position);
        if (count != 0)
        {
            valid.append(text.substr(position, count));
            position += count;
        }
        else
        {
            append_utf8(valid, 0xfffd);
            ++position;
        }
    }
    return valid;
}

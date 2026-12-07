#include "task_http_json.hpp"
#include "agent_hub_tool.hpp"

#include <charconv>
#include <limits>
#include <unordered_set>

namespace
{
struct InvalidJson {};

// 延续外层请求对象也计入 1000 层的输入限制。
constexpr std::size_t max_input_json_depth = 999;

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

    std::string read_input_json()
    {
        if (peek() != '{' && peek() != '[')
            throw InvalidJson{};
        std::string compact;
        append_value(compact, 0);
        return compact;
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

    void append_string(std::string &compact)
    {
        const auto start = position_;
        read_string();
        compact.append(input_.substr(start, position_ - start));
    }

    void append_value(std::string &compact, std::size_t depth)
    {
        skip_space();
        const char first = peek();
        if (first == '{' || first == '[')
        {
            if (depth >= max_input_json_depth)
                throw InvalidJson{};
            const char closing = first == '{' ? '}' : ']';
            ++position_;
            compact += first;
            skip_space();
            if (!consume(closing))
            {
                do
                {
                    if (first == '{')
                    {
                        skip_space();
                        append_string(compact);
                        skip_space();
                        require(':');
                        compact += ':';
                    }
                    append_value(compact, depth + 1);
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

}

std::optional<Task> parse_task_json(std::string_view body)
{
    try
    {
        JsonReader reader(body);
        reader.skip_space();
        reader.require('{');

        Task task;
        task.set_input_json("{}");
        std::unordered_set<std::string> seen;
        do
        {
            reader.skip_space();
            const auto name = reader.read_string();
            if (!seen.insert(name).second)
                return std::nullopt;
            reader.skip_space();
            reader.require(':');
            reader.skip_space();

            if (name == "title")
                task.set_title(reader.read_string());
            else if (name == "instruction")
                task.set_instruction(reader.read_string());
            else if (name == "input_json")
            {
                if (!reader.consume_null())
                    task.set_input_json(reader.read_input_json());
            }
            else if (name == "assigned_to" || name == "agent_session_id" || name == "parent_task_id")
            {
                if (name == "assigned_to" || !reader.consume_null())
                {
                    const auto id = reader.read_integer();
                    if (id < 0 || (id == 0 && name != "parent_task_id"))
                        return std::nullopt;
                    if (name == "agent_session_id")
                        task.set_agent_session_id(id);
                    else if (id > std::numeric_limits<int>::max())
                        return std::nullopt;
                    else if (name == "assigned_to")
                        task.set_assigned_to(static_cast<int>(id));
                    else
                        task.set_parent_task_id(static_cast<int>(id));
                }
            }
            else
            {
                return std::nullopt;
            }
            reader.skip_space();
        } while (reader.consume(','));
        reader.require('}');
        reader.skip_space();
        if (!reader.done() || !task.get_assigned_to() || !agent_hub_tool::has_text(task.get_title()) || !agent_hub_tool::has_text(task.get_instruction()))
            return std::nullopt;
        return task;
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

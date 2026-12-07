#ifndef AGENT_HUB_TOOL_HPP
#define AGENT_HUB_TOOL_HPP

#include <charconv>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

/**
 * @brief Shared path and text helpers. No HTTP, database or CLI policy.
 */

namespace agent_hub_tool
{
inline std::string path_to_utf8(const std::filesystem::path &path)
{
    const auto value = path.u8string();

    return std::string(
        reinterpret_cast<const char *>(value.data()),
        value.size());
}

inline constexpr std::string_view text_whitespace = " \t\r\n";

inline std::string_view trim(std::string_view value,
                            std::string_view whitespace = text_whitespace)
{
    const auto first = value.find_first_not_of(whitespace);
    if (first == std::string_view::npos)
        return value.substr(value.size());
    return value.substr(first, value.find_last_not_of(whitespace) - first + 1);
}

inline bool is_blank(std::string_view value)
{
    return value.find_first_not_of(text_whitespace) == std::string_view::npos;
}

inline bool has_text(std::string_view value)
{
    return !is_blank(value) && value.find('\0') == std::string_view::npos;
}

inline constexpr char ascii_lower(char value)
{
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value;
}

inline bool ascii_iequals(std::string_view lhs, std::string_view rhs)
{
    if (lhs.size() != rhs.size())
        return false;
    for (std::size_t i = 0; i < lhs.size(); ++i)
    {
        if (ascii_lower(lhs[i]) != ascii_lower(rhs[i]))
            return false;
    }
    return true;
}

inline void keep_tail(std::string &value, std::size_t byte_count)
{
    if (value.size() > byte_count)
        value.erase(0, value.size() - byte_count);
}

inline void strip_line_endings(std::string &value)
{
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n'))
        value.pop_back();
}

template <typename Integer>
inline std::optional<Integer> parse_integer(std::string_view value)
{
    if (value.empty())
        return std::nullopt;

    Integer result{};
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        return std::nullopt;
    return result;
}
}

#endif

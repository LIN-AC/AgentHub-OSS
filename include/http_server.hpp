#ifndef HTTP_SERVER_HPP
#define HTTP_SERVER_HPP

#include <cstdint>
#include <functional>
#include <string>

struct HttpRequest
{
    std::string method;
    std::string target;
    std::string content_type;
    std::string authorization;
    std::string body;
};

struct HttpResponse
{
    int status;
    std::string body;
};

/** @brief 仅在 IPv4 回环地址监听，逐个同步处理 HTTP 请求。监听失败时抛出 AgentHubError。 */
void serve_http(std::uint16_t port, const std::function<HttpResponse(const HttpRequest &)> &handler);

#endif

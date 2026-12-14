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
    // 少数已通过接入校验的请求需要等待外部回执。接入线程只交接连接。
    std::function<std::string()> deferred_body{};
};

/** @brief 在 IPv4 回环监听并串行处理请求，延后生成的响应由独立线程发送。 */
void serve_http(std::uint16_t port, const std::function<HttpResponse(const HttpRequest &)> &handler);

#endif

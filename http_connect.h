#ifndef HTTP_CONNECT_
#define HTTP_CONNECT_

#ifdef HTTPS
#include <openssl/ssl.h>
#include <openssl/err.h>
#endif

#include "threadpool.h"
#include "request.h"
#include "response.h"

enum class STATE;

namespace util { class IoDeadline; }

class HttpConnect: public Task {
    constexpr static int MAX_BUFSIZE = 2048;
    friend class Request;
    friend class Response;

public:
    HttpConnect(const int &epollfd, const int &pipe,
#ifdef HTTPS
            SSL *ssl,
#endif
            const int &sd, const std::string &ip, const int &port);
    HttpConnect(const HttpConnect&) = delete;
    HttpConnect& operator=(const HttpConnect&) = delete;
    ~HttpConnect();
    operator int();
    bool operator==(const Task *task);
    void run();
private:
    void modfd(int ev);
    void flushEvents();
    void pipeClose();
    bool isKeepAlive() const;
    void applyConnectionHeader();
    void parseRequestBodyLength();
    bool waitIo(short events, int timeout_ms = -1);
    bool waitIo(short events, const util::IoDeadline &deadline);
    void drainRequestBody();
    void init();
    void readData();
    void parse();
    void parseLine(char *data);
    void parseHead(char *data);
    void parseParam(char *data);
    void resolveClientIp(); // 解析当前请求的真实客户端 IP
#ifndef HTTPS
    bool parseProxyLine(const char *line);
#endif
    void writeData();
    bool writeHead();
    void initWriteLib();
    void initWriteFile(const std::string &filename);
    void setCookie();
    void setResponseState(int s, const char *err = nullptr);
    bool recordAbnormal();
    bool runDynamicLib();
    bool hostError(const std::string &host);
#ifdef HTTPS
    void handshake();
#endif

#ifdef USE_REDIS
    uint64_t session_id_;
#endif
    std::string lib_file_;
    int epollfd_;
    int pipe_;
    int sd_;
    STATE state_;
    std::string ip_;          // 当前请求生效的客户端 IP
    std::string peer_ip_;     // socket 直连对端 IP
    std::string origin_ip_;   // 连接级客户端 IP：普通连接为 peer，PROXY Protocol 解析后为真实来源
    int port_;                // 当前请求生效的客户端端口
    int peer_port_;           // socket 直连对端端口
    int origin_port_;         // 连接级客户端端口，与 origin_ip_ 对应
    std::string method_;
    std::string url_;
    bool keep_alive_;
    bool require_host_{ false };
    // 当前请求的 ip_/port_ 是否已解析为真实客户端（来自可信代理头或 PROXY Protocol）
    bool client_ip_resolved_{ false };
    // 连接级来源是否由 PROXY Protocol 解析得到，keep-alive 后续请求沿用该来源
    bool connection_ip_resolved_{ false };
#ifdef HTTPS
    SSL *ssl_;
    bool handshake_;
#else
    bool proxy_need_;
#endif

    // request
    Request request_;
    std::map<std::string, std::string, case_insensitive_compare> request_headers_;
    std::map<std::string, std::string> request_params_;
    char request_buf_[MAX_BUFSIZE];
    int request_read_byte_;
    size_t request_body_length_;
    
    // response
    Response response_;
    bool response_write_;
    bool response_chunk_;
    int response_state_;
    char response_buf_[MAX_BUFSIZE];
    size_t response_size_;
    std::map<std::string, std::string, case_insensitive_compare> response_headers_;
    std::set<Cookie> response_cookies_;
    char *response_file_ptr_;
    int response_file_fd_;
    size_t response_file_length_;
    size_t response_send_byte_;
    size_t response_have_byte_;
    std::string response_send_head_;
    uint32_t pending_events_{ 0 };
    bool pending_rearm_{ false };
};

#endif

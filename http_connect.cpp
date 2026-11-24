#include "base_class.h"
#include "blacklist.h"
#include "config.h"
#include "dynlib_cache.h"
#include "http_connect.h"
#include "util.h"

#ifdef USE_REDIS
#include "redis_pool.h"
extern RedisPool *pool;
#endif

extern std::string encoding;

enum class STATE {
    READ = 1,
    WRITE,
    CLOSE
};

// 在指定长度内查找 CRLF，不依赖缓冲区以'\0'结尾，避免满缓冲区时越界读取
static char *findCrlf(char *data, size_t len) {
    if (len < 2) return nullptr;
    char *end = data + len - 1;
    for (char *p = data; p < end; ++p) {
        if (p[0] == '\r' && p[1] == '\n') return p;
    }
    return nullptr;
}

/**
 * 1 recv end
 * 2 send head end
 * 3 send end
 * 4 keep-alive=false
 * 5 in black list
 * 101 recv err
 * 102 send head err
 * 103 send err
 */

HttpConnect::HttpConnect(const int &epollfd, const int &pipe,
#ifdef HTTPS
        SSL *ssl,
#endif
        const int &sd, const std::string &ip, const int &port): epollfd_{epollfd}, pipe_{pipe}, sd_{sd}, ip_{ip}, peer_ip_{ip}, origin_ip_{ip}, port_{port}, peer_port_{port}, origin_port_{port},
#ifdef HTTPS
        ssl_{ssl},
#endif
    request_{this}, response_{this} {
    int val = 1;
    if (setsockopt(sd_, IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val)) < 0) { // 关闭Nagle
        SPDLOG_WARN("setsockopt TCP_NODELAY: {}", strerror(errno));
    }
    response_file_ptr_ = nullptr;
    response_file_fd_ = -1;
    keep_alive_ = true;
    init();
#ifdef HTTPS
    handshake_ = false;
#else
    proxy_need_ = Config::getInstance()->isProxyProtocol();
#endif
    struct epoll_event ev;
    ev.data.ptr = this;
    ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET | EPOLLONESHOT;
    epoll_ctl(epollfd_, EPOLL_CTL_ADD, sd_, &ev);
}

HttpConnect::~HttpConnect() {
#ifdef HTTPS
    if (ssl_) {
        int ret = SSL_shutdown(ssl_);
        if (ret == 0) SSL_shutdown(ssl_);
        SSL_free(ssl_);
        ssl_ = nullptr;
    }
#endif
    shutdown(sd_, SHUT_RDWR);
    state_ = STATE::CLOSE;
    epoll_ctl(epollfd_, EPOLL_CTL_DEL, sd_, nullptr);
    if (response_file_ptr_ != nullptr) {
        munmap(response_file_ptr_, response_file_length_);
        response_file_ptr_ = nullptr;
    }
    if (response_file_fd_ >= 0) {
        close(response_file_fd_);
        response_file_fd_ = -1;
    }
    close(sd_);
    sd_ = -1;
}

void HttpConnect::modfd(int ev) {
    pending_events_ = static_cast<uint32_t>(ev);
    pending_rearm_ = true;
}

void HttpConnect::flushEvents() {
    if (! pending_rearm_) return;
    pending_rearm_ = false;
    struct epoll_event ev;
    ev.data.ptr = this;
    ev.events = pending_events_ | EPOLLET | EPOLLRDHUP | EPOLLONESHOT;
    epoll_ctl(epollfd_, EPOLL_CTL_MOD, sd_, &ev);
}

void HttpConnect::pipeClose() {
    state_ = STATE::CLOSE;
    HttpConnect *conn = this;
    uint8_t data[2];
    data[0] = 0x02; // type
    data[1] = sizeof(HttpConnect*); // length
    struct iovec iov[2];
    iov[0].iov_base = data;
    iov[0].iov_len = sizeof(data);
    iov[1].iov_base = &conn;
    iov[1].iov_len = sizeof(HttpConnect*);
    ssize_t ret = writev(pipe_, iov, 2);
    (void) ret;
}

bool HttpConnect::isKeepAlive() const {
    if (request_headers_.find("transfer-encoding") != request_headers_.end()) return false;
    auto iter = request_headers_.find("connection");
    if (iter == request_headers_.end()) return true;
    return strncasecmp(iter->second.c_str(), "close", 5) != 0;
}

void HttpConnect::applyConnectionHeader() {
    if (isKeepAlive()) {
        keep_alive_ = true;
        response_headers_.emplace("Connection", "keep-alive");
    } else {
        keep_alive_ = false;
        response_headers_.emplace("Connection", "close");
    }
}

void HttpConnect::parseRequestBodyLength() {
    auto iter = request_headers_.find("content-length");
    if (iter != request_headers_.end()) {
        try {
            request_body_length_ = std::stoull(iter->second);
        } catch (const std::exception &e) {
            request_body_length_ = 0;
        }
    } else {
        request_body_length_ = 0;
    }
}

bool HttpConnect::waitIo(short events, int timeout_ms) {
    return waitIo(events, util::IoDeadline(timeout_ms));
}

bool HttpConnect::waitIo(short events, const util::IoDeadline &deadline) {
    struct pollfd pfd{};
    pfd.fd = sd_;
    pfd.events = events;
    while (true) {
        const int timeout_ms = deadline.remainingMs();
        if (timeout_ms == 0) return false; // 已到期
        int ret = poll(&pfd, 1, timeout_ms);
        if (ret > 0) return true;
        if (ret == 0) return false; // 超时
        if (errno == EINTR) continue; // 按剩余时间重新计算
        return false;
    }
}

void HttpConnect::drainRequestBody() {
    if (! keep_alive_) return;
    if (request_body_length_ > 1024 * 1024) { // 大于1M的请求体直接关闭连接
        SPDLOG_WARN("socket:{}请求体过大({}),关闭连接", sd_, request_body_length_);
        throw 4;
    }
    if (request_read_byte_ > 0) { // 先消费缓冲区中残留的请求体字节
        int n = std::min(request_read_byte_, static_cast<int>(request_body_length_));
        if (n > 0) {
            request_read_byte_ -= n;
            request_body_length_ -= static_cast<size_t>(n);
            memmove(request_buf_, request_buf_ + n, static_cast<size_t>(request_read_byte_));
            request_buf_[request_read_byte_] = '\0';
        }
    }
    char tmp[1024];
    while (request_body_length_ > 0) {
        size_t min = std::min(1024ul, request_body_length_);
#ifdef HTTPS
        size_t len;
        int ret = SSL_read_ex(ssl_, tmp, min, &len);
        if (ret == 0) {
            int err = SSL_get_error(ssl_, ret);
            if (err == SSL_ERROR_ZERO_RETURN) throw 1; // 对端正常关闭了连接
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                if (! waitIo(err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, 5000)) {
                    SPDLOG_WARN("socket:{}等待请求体超时,关闭连接", sd_);
                    throw 4;
                }
                continue;
            }
            if (err == SSL_ERROR_SYSCALL) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (! waitIo(POLLIN, 5000)) {
                        SPDLOG_WARN("socket:{}等待请求体超时,关闭连接", sd_);
                        throw 4;
                    }
                    continue;
                }
                SPDLOG_ERROR("sd:{}, ssl: {}, 丢弃请求体syscall error: {}", sd_, err, strerror(errno));
                throw 4;
            }
            if (err == SSL_ERROR_SSL) {
                unsigned long e;
                char buf[256];
                while ((e = ERR_get_error()) != 0) {
                    ERR_error_string_n(e, buf, sizeof(buf));
                    SPDLOG_ERROR("sd:{}, ssl: {}, SSL error: {}", sd_, err, buf);
                }
                throw 4;
            }
            SPDLOG_ERROR("sd:{}, ssl: {}, 丢弃请求体unknown error", sd_, err);
            throw 4;
        }
#else
        ssize_t len = recv(sd_, tmp, min, 0);
        if (len == 0) throw 1; // 对端关闭了连接
        if (len == -1) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                SPDLOG_ERROR("sd:{},丢弃请求体recv:{}", sd_, strerror(errno));
                throw 4;
            }
            if (! waitIo(POLLIN, 5000)) {
                SPDLOG_WARN("socket:{}等待请求体超时,关闭连接", sd_);
                throw 4;
            }
            continue;
        }
#endif
        request_body_length_ -= len;
    }
}

void HttpConnect::init() {
    if (response_file_ptr_ != nullptr) {
        munmap(response_file_ptr_, response_file_length_);
        response_file_ptr_ = nullptr;
    }
    if (response_file_fd_ >= 0) {
        close(response_file_fd_);
        response_file_fd_ = -1;
    }
    if (! keep_alive_) {
        SPDLOG_DEBUG("keep-alive=false,关闭socket={}", sd_);
        throw 4;
    }
    keep_alive_ = false;
    require_host_ = false;
    request_read_byte_ = 0;
    request_buf_[0] = '\0';
    request_headers_.clear();
    request_params_.clear();
    state_ = STATE::READ;
    ip_ = origin_ip_;
    port_ = origin_port_;
    client_ip_resolved_ = connection_ip_resolved_;
    method_.clear();
    url_.clear();
    response_send_byte_ = 0;
    response_have_byte_ = 0;
    response_file_length_ = 0;
    request_body_length_ = 0;
    response_send_head_.clear();
    lib_file_.clear();
    response_write_ = false;
    response_chunk_ = false;
    response_state_ = 0;
    response_size_ = 0;
    response_headers_.clear();
    response_cookies_.clear();
    response_headers_.emplace("Content-Encoding", "identity");
#ifdef HTTPS
    response_headers_.emplace("Strict-Transport-Security", "max-age=31536000; includeSubDomains; preload");
#endif
}

void HttpConnect::readData() {
    if (request_read_byte_ == MAX_BUFSIZE) {
        request_buf_[request_read_byte_ - 1] = '\0';
        request_headers_["connection"] = "close";
        recordAbnormal();
        if (url_.empty()) {
            setResponseState(414, "<h1>414</h1>");
            SPDLOG_WARN("请求URI过大，超过缓冲区大小:{}", request_buf_);
        } else {
            setResponseState(431, "<h1>431</h1>");
            SPDLOG_WARN("单行请求头过大，超过缓冲区大小:{}", request_buf_);
        }
        state_ = STATE::WRITE;
        setCookie();
        modfd(EPOLLOUT);
        return;
    }
    while (request_read_byte_ < MAX_BUFSIZE) {
#ifdef HTTPS
        size_t len;
        int ret = SSL_read_ex(ssl_, request_buf_ + request_read_byte_, MAX_BUFSIZE - request_read_byte_, &len);
        if (ret == 0) {
            int err = SSL_get_error(ssl_, ret);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) break;
            if (err == SSL_ERROR_ZERO_RETURN) throw 101; // 对端正常关闭了连接
            if (err == SSL_ERROR_SYSCALL) {
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    SPDLOG_ERROR("sd:{}, ssl: {}, recv error: {}", sd_, err, strerror(errno));
                    throw 101;
                }
                break;
            }
            if (err == SSL_ERROR_SSL) {
                unsigned long e;
                char buf[256];
                while ((e = ERR_get_error()) != 0) {
                    ERR_error_string_n(e, buf, sizeof(buf));
                    SPDLOG_ERROR("sd:{}, ssl: {}, SSL error: {}", sd_, err, buf);
                }
                throw 101;
            }
            SPDLOG_ERROR("sd:{}, ssl: {}, unknown error", sd_, err);
            throw 101;
        }
#else
        ssize_t len = recv(sd_, request_buf_ + request_read_byte_, MAX_BUFSIZE - request_read_byte_, 0);
        if (len == 0) throw 1;
        if (len == -1) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                SPDLOG_ERROR("sd:{},recv:{}", sd_, strerror(errno));
                throw 101;
            }
            break;
        }
#endif
        request_read_byte_ += len;
    }
    if (request_read_byte_ < MAX_BUFSIZE) {
        request_buf_[request_read_byte_] = '\0';
    }
    parse();
}

void HttpConnect::parse() {
    char *str = request_buf_;
    char *s = findCrlf(str, static_cast<size_t>(request_read_byte_));
#ifndef HTTPS
    if (proxy_need_ && s && url_.empty()) {
        proxy_need_ = false;
        if (s - str >= 6 && memcmp(str, "PROXY ", 6) == 0) {
            if (! Config::getInstance()->isTrustedProxy(peer_ip_)) {
                SPDLOG_WARN("socket:{} 来自非可信代理{}的PROXY协议头，拒绝", sd_, peer_ip_);
                recordAbnormal();
                request_headers_["connection"] = "close";
                state_ = STATE::WRITE;
                setResponseState(400, "<h1>400</h1>");
                setCookie();
                modfd(EPOLLOUT);
                return;
            }
            *s++ = '\0';
            *s++ = '\0';
            size_t len = strlen(str) + 2;
            request_read_byte_ -= len;
            if (! parseProxyLine(str)) {
                SPDLOG_WARN("socket:{} PROXY协议头非法: {}", sd_, str);
                recordAbnormal();
                request_headers_["connection"] = "close";
                state_ = STATE::WRITE;
                setResponseState(400, "<h1>400</h1>");
                setCookie();
                modfd(EPOLLOUT);
                return;
            }
            str = s;
            s = findCrlf(str, static_cast<size_t>(request_read_byte_));
        }
    }
#endif
    while (s != nullptr && request_read_byte_ > 0) {
        *s++ = '\0';
        *s++ = '\0';
        size_t len = strlen(str) + 2;
        request_read_byte_ -= len;
        if (url_.empty()) {
            parseLine(str);
        } else {
            parseHead(str);
        }
        if (state_ == STATE::WRITE) {
            setCookie();
            str = s;
            break;
        }
        str = s;
        s = findCrlf(str, static_cast<size_t>(request_read_byte_));
    }
    memmove(request_buf_, str, request_read_byte_);
    if (request_read_byte_ < MAX_BUFSIZE) {
        request_buf_[request_read_byte_] = '\0';
    }
    if (state_ == STATE::WRITE) {
        resolveClientIp();
        auto iter = request_headers_.find("host");
        std::string host = iter == request_headers_.end() ? std::string{} : util::trim(iter->second);
        // 只在请求本身未出错时校验 Host
        if (response_state_ == 0 && (require_host_ || ! host.empty()) && hostError(host)) {
            SPDLOG_DEBUG("socket: {}, host error: {}", sd_, host);
            recordAbnormal();
            request_headers_["connection"] = "close";
            setResponseState(400, "<h1>400</h1>");
        }
        modfd(EPOLLOUT);
    } else {
        modfd(EPOLLIN);
    }
}

void HttpConnect::parseLine(char *data) {
    SPDLOG_INFO("socket:{} request:{}, ip: {}, port: {}", sd_, data, ip_, port_);
    char *url = strpbrk(data, " \t");
    if (url == nullptr) {
        recordAbnormal();
        request_headers_["connection"] = "close";
        state_ = STATE::WRITE;
        setResponseState(400, "<h1>400</h1>");
        SPDLOG_ERROR("解析url出错: nullptr, data: {}", data);
        return;
    }
    *url++ = '\0';
    for (int i = 0; data[i] != '\0'; i++) {
        if (data[i] >= 'a' && data[i] <= 'z')
            data[i] = data[i] - 32;
    }
    method_ = data;
    data = url;
    char *http_version = strpbrk(url, " \t");
    if (http_version == nullptr) {
        recordAbnormal();
        request_headers_["connection"] = "close";
        state_ = STATE::WRITE;
        setResponseState(400, "<h1>400</h1>");
        SPDLOG_ERROR("解析http version出错: nullptr, data: {}", data);
        return;
    }
    *http_version++ = '\0';
    /* if (strcasecmp(http_version, "HTTP/1.1") != 0) { */
    /*     request_headers_["connection"] = "close"; */
    /*     state_ = STATE::WRITE; */
    /*     setResponseState(505, "<h1>505</h1>"); */
    /*     SPDLOG_WARN("不支持的http版本: {}, 仅支持HTTP/1.1", http_version); */
    /*     return; */
    /* } */
    require_host_ = true;
    data = strchr(url, '?');
    if (data != nullptr) {
        *data++ = '\0';
        parseParam(data);
    }
    url_ = util::urlDecode(url);
    lib_file_.clear();
    auto resolveUrlLib = [this]() {
        const size_t start = url_.find_first_not_of('/');
        if (start == std::string::npos) return false;
        const size_t end = url_.find_first_of('/', start);
        const std::string appName = url_.substr(start,
            end == std::string::npos ? std::string::npos : end - start);
        return DynamicLibCache::instance().resolveWebapp(appName, lib_file_);
    };
    if (! resolveUrlLib()) {
        url_.erase(0, 1);
        url_.insert(0, Config::getInstance()->getRootUrl());
        if (! resolveUrlLib()) lib_file_.clear();
    }
}

void HttpConnect::parseHead(char *data) {
    data += strspn(data, " ");
    char *value = strchr(data, ':');
    if (value == nullptr) {
        state_ = STATE::WRITE;
        if (data[0] != '\0') {
            recordAbnormal();
            request_headers_["connection"] = "close";
            setResponseState(400, "<h1>400</h1>");
            SPDLOG_ERROR("解析请求头出错, 未找到':', data: {}", data);
        }
        return;
    }
    *value++ = '\0';
    value += strspn(value, " ");
    request_headers_.emplace(data, value);
}

void HttpConnect::resolveClientIp() {
    if (client_ip_resolved_) return; // PROXY Protocol 已给出真实来源
    Config *config = Config::getInstance();
    if (! config->isTrustedProxy(peer_ip_)) {
        // 非可信来源携带代理头，视为伪造请求
        if (response_state_ == 0 &&
            (request_headers_.find("X-Forwarded-For") != request_headers_.end() ||
             request_headers_.find("X-Real-IP") != request_headers_.end() ||
             request_headers_.find("X-Real-Port") != request_headers_.end())) {
            SPDLOG_WARN("socket:{} 来自非可信来源{}的代理头，拒绝", sd_, peer_ip_);
            recordAbnormal();
            request_headers_["connection"] = "close";
            setResponseState(400, "<h1>400</h1>");
        }
        return;
    }

    auto xff = request_headers_.find("X-Forwarded-For");
    if (xff != request_headers_.end()) {
        std::vector<std::string> chain;
        std::stringstream ss{xff->second};
        std::string item;
        bool valid = true;
        while (std::getline(ss, item, ',')) {
            std::string ip = util::canonicalIp(util::trim(item));
            if (ip.empty()) {
                valid = false;
                break;
            }
            chain.push_back(ip);
        }
        if (valid && ! chain.empty()) {
            // 从右向左跳过可信代理，第一个非可信地址即真实客户端
            for (auto iter = chain.rbegin(); iter != chain.rend(); ++iter) {
                if (! config->isTrustedProxy(*iter)) {
                    ip_ = *iter;
                    client_ip_resolved_ = true;
                    return;
                }
            }
        } else if (! valid) {
            SPDLOG_DEBUG("socket:{} X-Forwarded-For格式非法，已忽略", sd_);
        }
    }

    auto real = request_headers_.find("X-Real-IP");
    if (real != request_headers_.end()) {
        std::string ip = util::canonicalIp(util::trim(real->second));
        if (! ip.empty() && ! config->isTrustedProxy(ip)) {
            ip_ = ip;
            client_ip_resolved_ = true;
            auto realPort = request_headers_.find("X-Real-Port");
            if (realPort != request_headers_.end()) {
                char *end = nullptr;
                errno = 0;
                const long p = std::strtol(realPort->second.c_str(), &end, 10);
                if (errno == 0 && end != realPort->second.c_str() && *end == '\0' && p > 0 && p <= 65535) {
                    port_ = static_cast<int>(p);
                }
            }
        }
    }
}

void HttpConnect::parseParam(char *data) {
    char *param = data;
    while ((param = strchr(data, '&')) != nullptr) {
        *param++ = '\0';
        char *value = strchr(data, '=');
        if (value != nullptr) {
            *value++ = '\0';
            request_params_.emplace(util::urlDecode(data), util::urlDecode(value));
        } else {
            SPDLOG_WARN("请求参数{}未包含=", data);
        }
        data = param;
    }
    char *value = strchr(data, '=');
    if (value != nullptr) {
        *value++ = '\0';
        request_params_.emplace(util::urlDecode(data), util::urlDecode(value));
    } else {
        SPDLOG_WARN("请求参数{}未包含=", data);
    }
}

#ifndef HTTPS
bool HttpConnect::parseProxyLine(const char *line) {
    char proto[8] = {}, src[46] = {}, dst[46] = {};
    unsigned int sport = 0, dport = 0;
    char extra = 0;
    const int n = sscanf(line, "PROXY %7s %45s %45s %5u %5u %c", proto, src, dst, &sport, &dport, &extra);
    if (strcmp(proto, "UNKNOWN") == 0) {
        SPDLOG_INFO("socket:{} PROXY协议:UNKNOWN,保持原ip: {}, port: {}", sd_, ip_, port_);
        return true;
    }
    if (n == 5 && (strcmp(proto, "TCP4") == 0 || strcmp(proto, "TCP6") == 0)) {
        if (sport > 65535 || dport > 65535) {
            SPDLOG_WARN("socket:{} PROXY协议端口非法: {}", sd_, line);
            return false;
        }
        if (strcmp(proto, "TCP4") == 0) {
            in_addr v4src{}, v4dst{};
            if (inet_pton(AF_INET, src, &v4src) != 1 || inet_pton(AF_INET, dst, &v4dst) != 1) {
                SPDLOG_WARN("socket:{} PROXY协议ipv4非法: {}", sd_, line);
                return false;
            }
            ip_ = src;
        } else {
            in6_addr v6src{}, v6dst{};
            if (inet_pton(AF_INET6, src, &v6src) != 1 || inet_pton(AF_INET6, dst, &v6dst) != 1) {
                SPDLOG_WARN("socket:{} PROXY协议ipv6非法: {}", sd_, line);
                return false;
            }
            char text[INET6_ADDRSTRLEN] = {};
            if (IN6_IS_ADDR_V4MAPPED(&v6src)) {
                in_addr v4{};
                memcpy(&v4, v6src.s6_addr + 12, sizeof(v4));
                inet_ntop(AF_INET, &v4, text, sizeof(text));
            } else {
                inet_ntop(AF_INET6, &v6src, text, sizeof(text));
            }
            ip_ = text;
        }
        port_ = static_cast<int>(sport);
        origin_ip_ = ip_;
        origin_port_ = port_;
        connection_ip_resolved_ = true;
        client_ip_resolved_ = true;
        SPDLOG_DEBUG("socket:{} PROXY协议头解析成功, ip: {}, port: {}", sd_, ip_, port_);
        if (BlackList::getInstance()->contains(ip_)) {
            SPDLOG_INFO("socket:{} 真实ip {} 在黑名单内，关闭连接", sd_, ip_);
            throw 5;
        }
        return true;
    }
    return false;
}
#endif

HttpConnect::operator int() {
    return sd_;
}

bool HttpConnect::operator==(const Task *task) {
    if (this == task) {
        return true;
    }
    const HttpConnect *p = dynamic_cast<const HttpConnect*>(task);
    return p != nullptr && this->sd_ == p->sd_;
}

void HttpConnect::run() {
    try {
#ifdef HTTPS
        if (! handshake_) {
            handshake();
        } else
#endif
        if (state_ == STATE::READ) {
            readData();
        } else if (state_ == STATE::WRITE) {
            writeData();
        }
    } catch (int i) {
        SPDLOG_DEBUG("抛出了异常: {}", i);
        pipeClose();
        return;
    } catch (...) {
        SPDLOG_DEBUG("发生了未知异常");
        pipeClose();
        return;
    }
    flushEvents();
}

void HttpConnect::writeData() {
    if (response_state_ == 0) {
        parseRequestBodyLength();
        initWriteLib();
        if (! lib_file_.empty()) {
            try {
                bool ret = runDynamicLib();
                if (! ret) {
                    setResponseState(500, "<h1>500</h1>");
                    SPDLOG_DEBUG("socket:{},运行动态库错误", sd_);
                }
            } catch (int ex) {
                throw ex;
            }
        }
        drainRequestBody();
    }

    if (! response_send_head_.empty() && response_have_byte_ > 0 && response_file_ptr_ == nullptr && response_file_fd_ < 0) {
        response_send_head_.append(response_buf_, response_have_byte_);
        response_have_byte_ = 0;
    }
#ifndef HTTPS
    if (! response_send_head_.empty() && response_have_byte_ > 0 && response_file_fd_ >= 0 && response_have_byte_ <= 4096) {
        char filebuf[4096]; 
        ssize_t n = pread(response_file_fd_, filebuf, response_have_byte_, static_cast<off_t>(response_send_byte_));
        if (n <= 0) {
            if (n < 0) SPDLOG_ERROR("sd:{},read file:{}", sd_, strerror(errno));
            throw 103;
        }
        response_send_head_.append(filebuf, static_cast<size_t>(n));
        response_have_byte_ = 0;
    }
#endif
    if (! writeHead()) return;
    while (true) {
        if (response_have_byte_ == 0) {
            init();
            modfd(EPOLLIN);
            return;
        }
#ifdef HTTPS
        const char *data = response_file_ptr_;
        if (data == nullptr) {
            data = response_buf_;
        }
        size_t len;
        int ret = SSL_write_ex(ssl_, data + response_send_byte_, response_have_byte_, &len);
        if (ret == 0) {
            int err = SSL_get_error(ssl_, ret);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                modfd(EPOLLOUT);
                return;
            } else if (err == SSL_ERROR_ZERO_RETURN) { // 对端正常关闭了连接
                SPDLOG_INFO("sd:{} peer closed connection", sd_);
                throw 103;
            } else if (err == SSL_ERROR_SYSCALL) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    modfd(EPOLLOUT);
                    return;
                }
                SPDLOG_ERROR("sd:{}, ssl: {} send syscall error: {}", sd_, err, strerror(errno));
                throw 103;
            } else if (err == SSL_ERROR_SSL) {
                unsigned long e;
                char buf[256];
                while ((e = ERR_get_error()) != 0) {
                    ERR_error_string_n(e, buf, sizeof(buf));
                    SPDLOG_ERROR("sd:{}, ssl: {} SSL error: {}", sd_, err, buf);
                }
                throw 103;
            } else {
                SPDLOG_ERROR("sd:{}, ssl: {} send unknown error", sd_, err);
                throw 103;
            }
        }
        response_send_byte_ += len;
        response_have_byte_ -= len;
#else
        if (response_file_fd_ >= 0) { // 文件响应: sendfile 零拷贝
            off_t off = static_cast<off_t>(response_send_byte_);
            ssize_t len = sendfile(sd_, response_file_fd_, &off, response_have_byte_);
            if (len < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    modfd(EPOLLOUT);
                    return;
                }
                SPDLOG_ERROR("sd:{},sendfile:{}", sd_, strerror(errno));
                throw 103;
            }
            if (len == 0) throw 103; // 文件被截断或提前到达EOF
            response_send_byte_ += static_cast<size_t>(len);
            response_have_byte_ -= static_cast<size_t>(len);
            continue;
        }
        ssize_t len = send(sd_, response_buf_ + response_send_byte_, response_have_byte_, MSG_NOSIGNAL);
        if (len == 0) throw 3;
        if (len < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                SPDLOG_ERROR("sd:{},send:{}", sd_, strerror(errno));
                throw 103;
            } else {
                modfd(EPOLLOUT);
                return;
            }
        }
        response_send_byte_ += static_cast<size_t>(len);
        response_have_byte_ -= static_cast<size_t>(len);
#endif
    }
}

bool HttpConnect::writeHead() {
    while (! response_send_head_.empty()) {
#ifdef HTTPS
        size_t len;
        int ret = SSL_write_ex(ssl_, response_send_head_.c_str(), response_send_head_.size(), &len);
        if (ret == 0) {
            int err = SSL_get_error(ssl_, ret);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                modfd(EPOLLOUT);
                return false;
            } else if (err == SSL_ERROR_ZERO_RETURN) { // 对端正常关闭了连接
                SPDLOG_INFO("sd:{} peer closed connection", sd_);
                throw 102;
            } else if (err == SSL_ERROR_SYSCALL) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    modfd(EPOLLOUT);
                    return false;
                }
                SPDLOG_ERROR("sd:{}, ssl: {} send syscall error: {}", sd_, err, strerror(errno));
                throw 102;
            } else if (err == SSL_ERROR_SSL) {
                unsigned long e;
                char buf[256];
                while ((e = ERR_get_error()) != 0) {
                    ERR_error_string_n(e, buf, sizeof(buf));
                    SPDLOG_ERROR("sd:{}, ssl: {} SSL error: {}", sd_, err, buf);
                }
                throw 102;
            } else {
                SPDLOG_ERROR("sd:{}, ssl: {} send unknown error", sd_, err);
                throw 102;
            }
        }
#else
        ssize_t len = send(sd_, response_send_head_.c_str(), response_send_head_.size(), MSG_NOSIGNAL);
        if (len == 0) throw 2;
        if (len < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                SPDLOG_ERROR("sd:{},send head:{}", sd_, strerror(errno));
                throw 102;
            } else {
                modfd(EPOLLOUT);
            }
            return false;
        }
#endif
        response_send_head_.erase(0, len);
    }
    return true;
}

void HttpConnect::initWriteLib() {
    if (lib_file_.empty()) {
        const size_t start = url_.find_first_not_of('/');
        if (start == std::string::npos) {
            setResponseState(400, "<h1>400</h1>");
            SPDLOG_DEBUG("socket:{},解析动态库路径错误, url: {}", sd_, url_);
            return;
        }
        const size_t end = url_.find_first_of('/', start);
        const std::string appName = url_.substr(start,
            end == std::string::npos ? std::string::npos : end - start);
        if (! DynamicLibCache::instance().resolveWebapp(appName, lib_file_)) {
            lib_file_.clear();
        }
    }
    if (lib_file_.empty()) {
        SPDLOG_DEBUG("动态库路径错误, url: {}", url_);
        setResponseState(404, "<h1>404</h1>");
    }
}

void HttpConnect::initWriteFile(const std::string &filename) {
    if (response_state_ != 0) {
        return;
    }
    SPDLOG_DEBUG("init write file: {}", filename);
    struct stat st;
    if (stat(filename.c_str(), &st) == -1 || S_ISDIR(st.st_mode)) {
        setResponseState(404, "<h1>404</h1>");
        return;
    }
    std::string timebuf = util::httpDateOf(st.st_mtim.tv_sec);
    response_headers_.insert_or_assign("Last-Modified", timebuf);
    auto iter = request_headers_.find("If-Modified-Since");
    if (iter != request_headers_.end() && iter->second == timebuf) {
        setResponseState(304);
        return;
    }
    if (st.st_size == 0) {
        response_headers_.insert_or_assign("Content-Length", "0");
        setResponseState(200);
        return;
    }

    if (! (st.st_mode & S_IROTH)) { // 不可读
        SPDLOG_WARN("{}不可读", filename);
        setResponseState(403, "<h1>403</h1>");
    } else {
        int fd = open(filename.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            SPDLOG_ERROR("打开文件{}失败{}", filename, strerror(errno));
            setResponseState(500, "<h1>500</h1>");
            return;
        }
#ifdef HTTPS
        response_file_ptr_ = (char*)mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (reinterpret_cast<void*>(response_file_ptr_) == reinterpret_cast<void*>(-1)) {
            SPDLOG_ERROR("mmap失败{}", strerror(errno));
            setResponseState(500, "<h1>500</h1>");
            return;
        }
#else
        response_file_fd_ = fd; // sendfile 直接从fd输出，保持打开直到发送完成
#endif

        const auto &type = Config::getInstance()->getType();
        size_t index = filename.find_last_of('.');
        if (index != std::string::npos) {
            auto citer = type.find(filename.substr(index + 1));
            if (citer != type.cend()) {
                response_headers_.emplace("Content-Type", citer->second);
            } else {
                response_headers_.emplace("Content-Type", type.find("other")->second);
            }
        } else {
            response_headers_.emplace("Content-Type", type.find("other")->second);
        }
        auto ret = response_headers_.emplace("Accept-Ranges", "bytes");
        response_send_byte_ = 0;
        response_file_length_ = st.st_size;
        response_have_byte_ = st.st_size;

        auto iter = request_headers_.find("range");
        if (ret.first->second == "bytes" && iter != request_headers_.end()) {
            std::string str = iter->second;
            size_t index1 = str.find('='), index2 = str.find('-');
            size_t i1 = 0, i2 = response_file_length_;
            if (index1 != std::string::npos && index2 != std::string::npos) {
                try{
                    if (index1 + 1 != index2) {
                        i1 = std::stoull(str.substr(index1 + 1, index2).c_str());
                    }
                    if (index2 + 1 != str.size()) {
                        i2 = std::stoull(str.substr(index2 + 1).c_str());
                    }
                } catch (const std::exception &e) {
                    i1 = 0;
                    i2 = response_file_length_;
                }
            }
            if (i2 >= response_file_length_) i2 = response_file_length_ - 1;
            if (i1 <= i2) {
                std::string value = "bytes ";
                value.append(std::to_string(i1)).append("-").append(std::to_string(i2)).append("/").append(std::to_string(response_file_length_));
                response_headers_.insert_or_assign("Content-Range", value);
                response_send_byte_ = i1;
                response_have_byte_ = i2 - i1 + 1;
                response_headers_.insert_or_assign("Content-Length", std::to_string(response_have_byte_));
                setResponseState(206);
            } else {
                setResponseState(416, "<h1>416</h1>");
                SPDLOG_DEBUG("sd: {}, range请求的范围错误: {}", sd_, str);
                return;
            }
        }
        if (response_state_ == 0) {
            response_headers_.insert_or_assign("Content-Length", std::to_string(response_have_byte_));
            setResponseState(200);
        }
    }
}

void HttpConnect::setCookie() {
#ifdef USE_REDIS
    session_id_ = 0;
    if (pool == nullptr) return;
    RedisConn redis = pool->get();
    if (! redis) return;
    auto iter = request_headers_.find("cookie");
    if (iter == request_headers_.end()) {
        uint64_t u;
        while (true) {
            u = ((static_cast<uint64_t>(time(nullptr)) & 0xffffffff) << 32) | rand();
            if (redis->saveSession(u)) break;
            if (! redis->live()) return;
        }
        session_id_ = u;
        response_headers_.emplace("set-cookie", "session=" + std::to_string(u) + ";path=/;");
        SPDLOG_INFO("url:{}添加cookie:{}", url_, response_headers_.find("set-cookie")->second);
    } else {
        std::string s = iter->second;
        size_t index = s.find("session");
        if (index != std::string::npos) {
            size_t index1 = s.find(';', index);
            index = s.find('=', index);
            if (index != std::string::npos) s = s.substr(index + 1, index1 - index - 1);
        }
        if (index == std::string::npos || s.empty()) {
            SPDLOG_WARN("cookie错误: {}", s);
            uint64_t u;
            while (true) {
                u = ((static_cast<uint64_t>(time(nullptr)) & 0xffffffff) << 32) | rand();
                if (redis->saveSession(u)) break;
                if (! redis->live()) return;
            }
            session_id_ = u;
            response_headers_.emplace("set-cookie", "session=" + std::to_string(u) + ";path=/;");
        } else {
            try {
                uint64_t session = std::stoull(s);
                bool l = redis->updateExpire(session);
                if (! l) throw std::invalid_argument("更新过期时间失败");
                session_id_ = session;
            } catch (std::exception &e) {
                uint64_t u;
                while (true) {
                    u = ((static_cast<uint64_t>(time(nullptr)) & 0xffffffff) << 32) | rand();
                    if (redis->saveSession(u)) break;
                    if (! redis->live()) return;
                }
                SPDLOG_WARN("cookie {}错误: {}", iter->second, e.what());
                session_id_ = u;
                response_headers_.emplace("set-cookie", "session=" + std::to_string(u) + ";path=/;");
            }
        }
    }
#endif
}

bool HttpConnect::recordAbnormal() {
    Config *config = Config::getInstance();
    if (! config->isAutoBan()) return false;
    const std::string &target = client_ip_resolved_ ? ip_ : peer_ip_;
    if (config->isTrustedProxy(target)) {
        // 避免把可信代理本身封禁，导致所有经代理的客户端不可用
        SPDLOG_DEBUG("socket:{} 跳过对可信代理{}的自动封禁", sd_, target);
        return false;
    }
    return BlackList::getInstance()->recordAbnormal(target, config->getBanThreshold(), config->getBanWindow());
}

void HttpConnect::setResponseState(int s, const char *str) {
    applyConnectionHeader();
    response_headers_.emplace("Date", util::httpDateNow());
    response_state_ = s;
    response_send_head_ = "HTTP/1.1 ";
    response_send_head_.append(std::to_string(s)).append("\r\n");
    if (str != nullptr) response_headers_.erase("content-length");
    response_headers_.emplace("Content-Type", std::string("text/html;charset=").append(encoding));
    for (auto it = response_headers_.cbegin(); it != response_headers_.cend(); it++) {
        response_send_head_.append(it->first).append(":").append(it->second).append("\r\n");
    }
    for (auto it = response_cookies_.cbegin(); it != response_cookies_.cend(); ++it) {
        response_send_head_.append("Set-Cookie: ").append(it->to_string()).append("\r\n");
    }
    SPDLOG_TRACE("socket:{} response:{}", sd_, response_send_head_);
    if (str != nullptr) {
        response_send_head_.append("Content-Length: ").append(std::to_string(strlen(str))).append("\r\n\r\n").append(str);
        response_have_byte_ = 0;
    } else {
        response_send_head_.append("\r\n");
    }
}

bool HttpConnect::runDynamicLib() {
    if (lib_file_.empty()) return false;
    auto entry = DynamicLibCache::instance().acquire(lib_file_);
    if (entry == nullptr) return false;
    auto c = (entry->create)();
    if (c == nullptr) return false;
    struct LibGuard {
        void (*destroy)(BaseClass *){nullptr};
        BaseClass *ptr{nullptr};
        ~LibGuard() {
            if (ptr != nullptr && destroy != nullptr) destroy(ptr);
        }
    } guard{entry->destroy, c};
    applyConnectionHeader();
    char filename[256] = {'\0'};
    const std::string lib_dir = lib_file_.substr(0, lib_file_.find_last_of('/') + 1);
    c->service(&request_, &response_, lib_dir, filename);
    if (filename[0] != '\0' && ! response_write_) {
        std::string name = filename;
        if (name[0] != '/' && name[0] != '\\' && name.compare(0, lib_dir.size(), lib_dir) != 0) {
            name = lib_dir + name;
        }
        initWriteFile(name);
        return true;
    }
    if (! response_write_) {
        response_have_byte_ = response_size_;
        response_headers_.insert_or_assign("Content-Length", std::to_string(response_size_));
        if (response_state_ == 0) response_state_ = 200;
        setResponseState(response_state_);
    } else {
        SPDLOG_DEBUG("socket:{} lib response status: {}", sd_, response_state_);
        response_.flush();
        if (response_chunk_) {
            const char *buf = "0\r\n\r\n";
            int size = sizeof("0\r\n\r\n") - 1;
            while (size > 0) {
#ifdef HTTPS
                size_t len;
                int ret = SSL_write_ex(ssl_, buf, size, &len);
                if (ret == 0) {
                    int err = SSL_get_error(ssl_, ret);
                    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                        if (! waitIo(err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, -1)) throw 103;
                        continue;
                    }
                    if (err == SSL_ERROR_SYSCALL) {
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            if (! waitIo(POLLOUT, -1)) throw 103;
                            continue;
                        }
                    }
                    throw 103;
                }
                buf += len;
                size -= static_cast<int>(len);
#else
                ssize_t len = send(sd_, buf, size, MSG_NOSIGNAL);
                if (len > 0) {
                    buf += len;
                    size -= static_cast<int>(len);
                } else if (len < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        if (! waitIo(POLLOUT, -1)) throw 103;
                        continue;
                    }
                    throw 103;
                } else {
                    throw 3;
                }
#endif
            }
        }
    }
    return true;
}

bool HttpConnect::hostError(const std::string &host) {
    if (host.empty()) return true;

    for (const unsigned char c : host) {
        // 禁止空白、控制字符与路径分隔符
        if (c <= 0x20 || c == 0x7f || c == '/' || c == '\\') return true;
    }
    const size_t colon = host.find(':');
    if (colon != std::string::npos && colon == host.rfind(':')) {
        const std::string port = host.substr(colon + 1);
        if (port.empty() || port.size() > 5) return true;
        unsigned int value = 0;
        for (const char c : port) {
            if (c < '0' || c > '9') return true;
            value = value * 10 + static_cast<unsigned int>(c - '0');
        }
        if (value > 65535) return true;
    }
    return false;
}

#ifdef HTTPS
void HttpConnect::handshake() {
    if (handshake_) return;
    int ret = SSL_accept(ssl_);
    if (ret == 1) {
        modfd(EPOLLIN);
        SPDLOG_DEBUG("socket: {} tls握手完成", sd_);
        handshake_ = true;
        return;
    }
    int err = SSL_get_error(ssl_, ret);

    if (err == SSL_ERROR_WANT_READ) {
        modfd(EPOLLIN);
    } else if (err == SSL_ERROR_WANT_WRITE) {
        modfd(EPOLLOUT);
    } else {
        pipeClose();
    }
}
#endif


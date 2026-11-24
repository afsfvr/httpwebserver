#include "http_connect.h"
#include "response.h"
#include "util.h"

extern std::string encoding;

Response::Response(HttpConnect *conn): conn_{conn} {}

void Response::setContentLength(size_t len) {
    setHeader("Content-Length", std::to_string(len));
}

void Response::sendError(int num, const std::string &errmsg, int timeout_ms) {
    if (! conn_ || conn_->response_write_) return;
    conn_->response_state_ = num;
    size_t size = errmsg.size();
    setContentLength(errmsg.size());
    conn_->response_size_ = 0;
    const util::IoDeadline deadline{ timeout_ms };
    flush(deadline);
    writeLen(errmsg.data(), size, deadline);
}

void Response::sendRedirect(const std::string &url, int timeout_ms) {
    if (! conn_ || conn_->response_write_) return;
    conn_->response_state_ = 302;
    setContentLength(0);
    conn_->response_size_ = 0;
    setHeader("Location", url);
    const util::IoDeadline deadline{ timeout_ms };
    flush(deadline);
}

void Response::addCookie(const Cookie &cookie) {
    if (conn_ && !conn_->response_write_) conn_->response_cookies_.insert(cookie);
}

const Cookie *Response::getCookie(const std::string &name, const std::string &domain) const {
    if (! conn_ || conn_->response_write_) return nullptr;
    for (auto iter = conn_->response_cookies_.begin(); iter != conn_->response_cookies_.end(); ++iter) {
        if (iter->domain() == domain && iter->name() == name) return &(*iter);
    }
    return nullptr;
}

std::set<Cookie> *Response::getCookies() {
    if (conn_) return &conn_->response_cookies_;
    return nullptr;
}

bool Response::addHeader(const std::string &key, const std::string &value) {
    if (! conn_ || conn_->response_write_) return false;
    return conn_->response_headers_.insert(std::make_pair(key, value)).second;
}

void Response::setHeader(const std::string &key, const std::string &value) {
    if (! conn_ || conn_->response_write_) return;
    conn_->response_headers_.insert_or_assign(key, value);
}

std::string *Response::getHeader(const std::string &key) const {
    if (! conn_) return nullptr;
    auto it = conn_->response_headers_.find(key);
    if (it == conn_->response_headers_.end()) {
        return nullptr;
    } else {
        return &it->second;
    }
}

std::map<std::string, std::string, case_insensitive_compare> *Response::getHeaders() {
    if (! conn_) return nullptr;
    return &conn_->response_headers_;
}

std::string Response::decimalToHex(size_t num) const {
    if (num == 0) return "0";
    std::string s;
    while (num > 0) {
        int remainder = num % 16;
        if (remainder < 10) {
            s.push_back('0' + remainder);
        } else {
            s.push_back('A' + remainder - 10);
        }
        num /= 16;
    }
    for (int i = 0, j = s.size() - 1; i < j; i++, j--) {
        char c = s[i];
        s[i] = s[j];
        s[j] = c;
    }
    return s;
}

void Response::writeData(const void *buf, const size_t size, int timeout_ms) {
    if (! conn_ || size == 0) return;
    if (size + conn_->response_size_ > HttpConnect::MAX_BUFSIZE) {
        const util::IoDeadline deadline{ timeout_ms };
        flush(deadline);
        if (conn_->response_chunk_) {
            std::string s = decimalToHex(size).append("\r\n");
            writeLen(s.data(), s.size(), deadline);
        }
        writeLen(buf, size, deadline);
        if (conn_->response_chunk_) writeLen("\r\n", 2, deadline);
    } else {
        memcpy(conn_->response_buf_ + conn_->response_size_, buf, size);
        conn_->response_size_ += size;
    }
}

void Response::writeData(const std::string &str, int timeout_ms) {
    writeData(str.data(), str.size(), timeout_ms);
}

void Response::writeLen(const void *buf, size_t size, const util::IoDeadline &deadline) const {
    if (!conn_ || conn_->sd_ < 0) return;
    if (size <= 0) return;
    const char *p = static_cast<const char *>(buf);
    while (size > 0) {
#ifdef HTTPS
        if (conn_->ssl_ == nullptr) return;
        size_t len;
        int ret = SSL_write_ex(conn_->ssl_, p, size, &len);
        if (ret == 0) {
            int err = SSL_get_error(conn_->ssl_, ret);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                if (! conn_->waitIo(err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline)) throw 103;
                continue;
            }
            if (err == SSL_ERROR_SYSCALL) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (! conn_->waitIo(POLLOUT, deadline)) throw 103;
                    continue;
                }
            }
            throw 103;
        }
#else
        ssize_t len = send(conn_->sd_, p, size, MSG_NOSIGNAL);
        if (len < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (! conn_->waitIo(POLLOUT, deadline)) throw 103; // 等待可写超时
                continue;
            }
            throw 103;
        }
        if (len == 0) throw 103;
#endif
        p += len;
        size -= static_cast<size_t>(len);
    }
}

void Response::writeV(struct iovec *iov, int cnt, const util::IoDeadline &deadline) const {
    if (!conn_ || conn_->sd_ < 0) return;
    if (cnt <= 0) return;
    while (true) {
#ifdef HTTPS
        for (int i = 0; i < cnt; i++) {
            writeLen(iov[i].iov_base, iov[i].iov_len, deadline);
        }
        return;
#else
        ssize_t len = writev(conn_->sd_, iov, cnt);
        if (len < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (! conn_->waitIo(POLLOUT, deadline)) throw 103; // 等待可写超时
                continue;
            }
            throw 103;
        }
        if (len == 0) throw 103;
        ssize_t rest = len;
        while (rest > 0) { // 部分发送: 推进未完成的iovec
            struct iovec *cur = iov;
            if (cur->iov_len <= static_cast<size_t>(rest)) {
                rest -= static_cast<ssize_t>(cur->iov_len);
                iov++;
                cnt--;
                continue;
            }
            cur->iov_base = static_cast<char *>(cur->iov_base) + rest;
            cur->iov_len -= static_cast<size_t>(rest);
            rest = 0;
        }
        if (cnt == 0) return;
#endif
    }
}

void Response::writeFile(const std::string &filename, int timeout_ms) {
    if (!conn_ || conn_->sd_ < 0) return;
    struct stat st;
    if (stat(filename.c_str(), &st) != 0 || ! S_ISREG(st.st_mode)) return;
    int fd = open(filename.c_str(), O_RDONLY);
    if (fd == -1) {
        SPDLOG_ERROR("打开文件{}失败: {}", filename, strerror(errno));
        return;
    }
    size_t file_size = static_cast<size_t>(st.st_size);
    void *mapped = MAP_FAILED;
    if (file_size > 0) {
        mapped = mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (mapped == MAP_FAILED) {
            SPDLOG_WARN("mmap文件{}失败,回退为逐块读取: {}", filename, strerror(errno));
        }
    }
    try {
        const util::IoDeadline deadline{ timeout_ms };
        flush(deadline);
        if (file_size > 0) {
            if (conn_->response_chunk_) {
                std::string buf = decimalToHex(file_size).append("\r\n");
                writeLen(buf.data(), buf.size(), deadline);
            }
            if (mapped != MAP_FAILED) {
                writeLen(mapped, file_size, deadline);
                if (conn_->response_chunk_) writeLen("\r\n", 2, deadline);
            } else {
                char buf[65536];
                size_t total = 0;
                while (total < file_size) {
                    size_t need = std::min(sizeof(buf), file_size - total);
                    ssize_t n = read(fd, buf, need);
                    if (n < 0) {
                        if (errno == EINTR) continue;
                        SPDLOG_ERROR("读取文件{}失败: {}", filename, strerror(errno));
                        throw 103;
                    }
                    if (n == 0) break;
                    if (conn_->response_chunk_) {
                        std::string s = decimalToHex(static_cast<size_t>(n)).append("\r\n");
                        writeLen(s.data(), s.size(), deadline);
                    }
                    writeLen(buf, static_cast<size_t>(n), deadline);
                    if (conn_->response_chunk_) writeLen("\r\n", 2, deadline);
                    total += static_cast<size_t>(n);
                }
            }
        }
    } catch (...) {
        if (mapped != MAP_FAILED) munmap(mapped, file_size);
        close(fd);
        throw;
    }
    if (mapped != MAP_FAILED) munmap(mapped, file_size);
    close(fd);
}

void Response::flush(int timeout_ms) {
    flush(util::IoDeadline(timeout_ms));
}

void Response::flush(const util::IoDeadline &deadline) {
    if (! conn_) return;
    if (! conn_->response_write_) {
        conn_->response_chunk_ = false;
        std::string buf;
        buf.reserve(512);
        buf.append("HTTP/1.1 ");
        if (conn_->response_state_ == 0) {
            conn_->response_state_ = 200;
            buf.append("200\r\n");
        } else {
            buf.append(std::to_string(conn_->response_state_)).append("\r\n");
        }
        conn_->response_headers_.emplace("Content-Type", std::string("text/html;charset=").append(encoding));
        for (auto it = conn_->response_headers_.cbegin(); it != conn_->response_headers_.cend(); ++it) {
            buf.append(it->first).append(":").append(it->second).append("\r\n");
        }
        for (auto it = conn_->response_cookies_.cbegin(); it != conn_->response_cookies_.cend(); ++it) {
            buf.append("Set-Cookie: ").append(it->to_string()).append("\r\n");
        }
        if (conn_->response_headers_.find("content-length") == conn_->response_headers_.end() && conn_->keep_alive_) {
            buf.append("Transfer-Encoding: chunked\r\n");
            conn_->response_chunk_ = true;
        }
        buf.append("Date: ").append(util::httpDateNow()).append("\r\n\r\n");
        if (conn_->response_size_ > 0) {
            // 响应头与已缓冲正文合并为一次 writev 发出
            std::string hexbuf;
            struct iovec iov[3];
            int n = 0;
            iov[n].iov_base = const_cast<char *>(buf.data());
            iov[n].iov_len = buf.size();
            n++;
            if (conn_->response_chunk_) {
                hexbuf = decimalToHex(conn_->response_size_).append("\r\n");
                iov[n].iov_base = hexbuf.data();
                iov[n].iov_len = hexbuf.size();
                n++;
            }
            iov[n].iov_base = conn_->response_buf_;
            iov[n].iov_len = conn_->response_size_;
            n++;
            writeV(iov, n, deadline);
        } else {
            writeLen(buf.data(), buf.size(), deadline);
        }
        conn_->response_write_ = true;
        conn_->response_size_ = 0;
        return;
    }
    if (conn_->response_size_ > 0) {
        if (conn_->response_chunk_) {
            std::string hexbuf = decimalToHex(conn_->response_size_).append("\r\n");
            struct iovec iov[3];
            int n = 0;
            iov[n].iov_base = hexbuf.data();
            iov[n].iov_len = hexbuf.size();
            n++;
            iov[n].iov_base = conn_->response_buf_;
            iov[n].iov_len = conn_->response_size_;
            n++;
            iov[n].iov_base = const_cast<char *>("\r\n");
            iov[n].iov_len = 2;
            n++;
            writeV(iov, n, deadline);
        } else {
            writeLen(conn_->response_buf_, conn_->response_size_, deadline);
        }
    }
    conn_->response_size_ = 0;
}

void Response::setStatus(int status) {
    if (conn_) conn_->response_state_ = status;
}

int Response::getStatus() const {
    if (conn_) return conn_->response_state_;
    return 0;
}


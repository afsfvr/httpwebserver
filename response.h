#ifndef RESPONSE_H_
#define RESPONSE_H_

#include <set>
#ifdef HTTPS
#include <openssl/ssl.h>
#endif

#include "cookie.h"

#ifndef CASE_INSENSITIVE_COMPARE_STRUCT
#define CASE_INSENSITIVE_COMPARE_STRUCT
struct case_insensitive_compare {
    bool operator()(const std::string &a, const std::string &b) const {
        return std::lexicographical_compare(a.cbegin(), a.cend(), b.cbegin(), b.cend(), [](const char c1, const char c2) {return std::tolower(c1) < std::tolower(c2);});
    }
};
#endif

class HttpConnect;
namespace util { class IoDeadline; }
class Response {
    Response(const Response &) = delete;
    Response &operator=(const Response &) = delete;
    friend class HttpConnect;

public:
    Response(HttpConnect *conn);
    void setContentLength(size_t len);
    void sendError(int num, const std::string &errmsg = "", int timeout_ms = -1);
    void sendRedirect(const std::string &url, int timeout_ms = -1);
    void addCookie(const Cookie &cookie);
    const Cookie *getCookie(const std::string &name, const std::string &domain = "") const;
    std::set<Cookie> *getCookies();
    bool addHeader(const std::string &key, const std::string &value);
    void setHeader(const std::string &key, const std::string &value);
    std::string *getHeader(const std::string &key) const;
    std::map<std::string, std::string, case_insensitive_compare> *getHeaders();
    void writeData(const void *buf, const size_t size, int timeout_ms = -1);
    void writeData(const std::string &str, int timeout_ms = -1);
    void writeFile(const std::string &filename, int timeout_ms = -1);
    void flush(int timeout_ms = -1);
    void setStatus(int status);
    int getStatus() const;
private:
    void flush(const util::IoDeadline &deadline);
    void writeLen(const void *buf, size_t size, const util::IoDeadline &deadline) const;
    void writeV(struct iovec *iov, int cnt, const util::IoDeadline &deadline) const;
    std::string decimalToHex(size_t num) const;

    HttpConnect *conn_;
};

#endif

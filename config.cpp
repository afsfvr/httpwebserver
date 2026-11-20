#include "config.h"
#include "util.h"

Config::Config() {
    type_.emplace("css", "text/css");
    type_.emplace("xml", "application/xml");
    type_.emplace("png", "image/png");
    type_.emplace("jpeg", "image/jpeg");
    type_.emplace("txt", "text/plain");
    type_.emplace("ico", "image/x-icon");
    type_.emplace("avi", "video/x-msvideo");
    type_.emplace("json", "application/json");
    type_.emplace("htm", "text/html");
    type_.emplace("mp4", "video/mp4");
    type_.emplace("mp3", "audio/mpeg");
    type_.emplace("pdf", "application/pdf");
    type_.emplace("js", "application/javascript");
    type_.emplace("html", "text/html");
    type_.emplace("gif", "image/gif");
    type_.emplace("jpg", "image/jpeg");
    type_.emplace("other", "application/octet-stream");
}

Config *Config::getInstance() {
    static Config config;
    return &config;
}

bool Config::parseCidr(const std::string &value, CidrRule &rule) {
    std::string ipPart = value;
    std::string prefixPart;
    const size_t slash = value.find('/');
    const bool hasPrefix = slash != std::string::npos;
    if (hasPrefix) {
        ipPart = value.substr(0, slash);
        prefixPart = value.substr(slash + 1);
    }
    if (! util::parseIp(ipPart, rule.family, rule.addr)) return false;
    const int maxPrefix = rule.family == AF_INET ? 32 : 128;
    if (! hasPrefix) {
        rule.prefix = maxPrefix;
        return true;
    }
    if (prefixPart.empty()) return false;
    char *end = nullptr;
    errno = 0;
    const long prefix = std::strtol(prefixPart.c_str(), &end, 10);
    if (errno != 0 || end == prefixPart.c_str() || *end != '\0' || prefix < 0 || prefix > maxPrefix) {
        return false;
    }
    rule.prefix = static_cast<int>(prefix);
    return true;
}

bool Config::isTrustedProxy(const std::string &ip) const {
    int family = 0;
    unsigned char addr[16] = {};
    if (! util::parseIp(ip, family, addr)) return false;
    for (const auto &rule : trusted_proxies_) {
        if (rule.family != family) continue;
        const int full = rule.prefix / 8;
        const int rem = rule.prefix % 8;
        if (full > 0 && std::memcmp(addr, rule.addr, static_cast<size_t>(full)) != 0) continue;
        if (rem != 0) {
            const unsigned char mask = static_cast<unsigned char>(0xFFu << (8 - rem));
            if ((addr[full] & mask) != (rule.addr[full] & mask)) continue;
        }
        return true;
    }
    return false;
}

void Config::parse(int argc, char *argv[]) {
    if (argc == 0 || argv == nullptr) {
        throw std::invalid_argument(std::string("参数非法:nullptr"));
    }
    struct option argarr[] = {
#ifdef HTTPS
        {"ssl-cert", 1, nullptr, 0},
        {"ssl-key", 1, nullptr, 0},
#else // HTTPS
        {"proxy-protocol", 0, nullptr, 0},
#endif // HTTPS
        {"ipv4", 0, nullptr, '4'},
        {"ipv6", 0, nullptr, '6'},
        {"port", 1, nullptr, 'p'},
        {"threads", 1, nullptr, 't'},
        {"workdir", 1, nullptr, 'W'},
        {"daemon", 0, nullptr, 'd'},
#ifndef NO_LOG
#define LOG_STR "l:f:"
        {"log-level", 1, nullptr, 'l'},
        {"log-file", 1, nullptr, 'f'},
#else
#define LOG_STR ""
#endif // NO_LOG
        {"webapps", 1, nullptr, 'w'},
        {"root-url", 1, nullptr, 'r'},
        {"ban-threshold", 1, nullptr, 0},
        {"ban-window", 1, nullptr, 0},
        {"trusted-proxy", 1, nullptr, 0},
#ifdef USE_REDIS
#define REDIS_STR "i:P:u:m:M:c:"
        {"redis-ip", 1, nullptr, 'i'},
        {"redis-port", 1, nullptr, 'P'},
        {"redis-username", 1, nullptr, 'u'},
        {"redis-passwd", 1, nullptr, 'S'},
        {"redis-min-idle", 1, nullptr, 'm'},
        {"redis-max-idle", 1, nullptr, 'M'},
        {"redis-max-count", 1, nullptr, 'c'},
#else
#define REDIS_STR ""
#endif // USE_REDIS
        {"help", 0, nullptr, 'h'},
        {nullptr, 0, nullptr, 0} };
    int index = 0, c = -1;
    while ((c = getopt_long(argc, argv, "46p:t:W:d" LOG_STR "w:r:" REDIS_STR "h", argarr, &index)) >= 0) {
        switch (c) {
        case 0:
            if (strcmp(argarr[index].name, "ban-threshold") == 0) {
                this->ban_threshold_ = atoi(optarg);
            } else if (strcmp(argarr[index].name, "ban-window") == 0) {
                this->ban_window_ = atoi(optarg);
            } else if (strcmp(argarr[index].name, "trusted-proxy") == 0) {
                CidrRule rule;
                if (! parseCidr(optarg, rule)) {
                    std::cerr << "可信代理地址非法: " << optarg << std::endl;
                    exit(1);
                }
                trusted_proxies_.push_back(rule);
            }
#ifdef HTTPS
            else if (strncmp(argarr[index].name, "ssl-cert", 8) == 0) {
                cert_ = optarg;
            } else if (strncmp(argarr[index].name, "ssl-key", 7) == 0) {
                key_ = optarg;
            }
#else // HTTPS
            else if (strncmp(argarr[index].name, "proxy-protocol", 14) == 0) {
                this->proxy_protocol_ = true;
            }
#endif // HTTPS
            break;
        case '4':
            this->ipv4_ = true;
            break;
        case '6':
            this->ipv6_ = true;
            break;
        case 'p':
            this->port_ = atoi(optarg);
            break;
        case 't':
            this->thread_num_ = atoi(optarg);
            break;
        case 'W':
            this->work_dir_ = optarg;
            break;
        case 'd':
            this->daemon_ = true;
            break;
#ifndef NO_LOG
        case 'l':
            if (strcasecmp(optarg, "trace") == 0) {
                this->log_level_ = 0;
            } else if (strcasecmp(optarg, "debug") == 0) {
                this->log_level_ = 1;
            } else if (strcasecmp(optarg, "info") == 0) {
                this->log_level_ = 2;
            } else if (strcasecmp(optarg, "warn") == 0) {
                this->log_level_ = 3;
            } else if (strcasecmp(optarg, "error") == 0) {
                this->log_level_ = 4;
            } else if (strcasecmp(optarg, "critical") == 0) {
                this->log_level_ = 5;
            } else if (strcasecmp(optarg, "off") == 0) {
                this->log_level_ = 6;
            } else {
                this->log_level_ = atoi(optarg);
                if (this->log_level_ < 0) {
                    this->log_level_ = 0;
                } else if (this->log_level_ > 7) {
                    this->log_level_ = 7;
                }
            }
            break;
        case 'f':
            this->log_file_ = optarg;
            break;
#endif // NO_LOG
        case 'w':
            this->webapps_path_ = optarg;
            break;
        case 'r':
            this->root_url_ = optarg;
            break;
#ifdef USE_REDIS
        case 'i':
            this->redis_ip_ = optarg;
            break;
        case 'P':
            this->redis_port_ = atoi(optarg);
            break;
        case 'u':
            this->redis_username_ = optarg;
            break;
        case 'S':
            this->redis_passwd_ = optarg;
            break;
        case 'm':
            this->redis_min_idle_ = atoi(optarg);
            break;
        case 'M':
            this->redis_max_idle_ = atoi(optarg);
            break;
        case 'c':
            this->redis_max_count_ = atoi(optarg);
            break;
#endif // USE_REDIS
        case 'h':
#ifdef HTTPS
            std::cout << "\t--ssl-cert\t\tssl证书位置" << std::endl;
            std::cout << "\t--ssl-key\t\tssl私钥位置" << std::endl;
#else // HTTPS
            std::cout << "\t--proxy-protocol\t启用PROXY Protocol V1协议头解析" << std::endl;
#endif // HTTPS
            std::cout << "-4\t--ipv4\t\t\t允许ipv4访问" << std::endl;
            std::cout << "-6\t--ipv6\t\t\t允许ipv6访问" << std::endl;
            std::cout << "\t\t\t\t不带这两个参数时同时允许ipv4和ipv6" << std::endl;
            std::cout << "-p\t--port\t\t\t监听端口，默认8888" << std::endl;
            std::cout << "-t\t--threads\t\t线程数量，默认8" << std::endl;
            std::cout << "-W\t--workdir\t\t工作路径，需为绝对路径" << std::endl;
            std::cout << "-d\t--daemon\t\t以守护进程方式运行" << std::endl;
#ifndef NO_LOG
            std::cout << "-l\t--log-level\t\t日志级别,0-trace,1-debug,2-info,3-warn,4-error,5-critical,6-off默认2" << std::endl;
            std::cout << "-f\t--log-file\t\t日志文件路径" << std::endl;
#endif //NO_LOG
            std::cout << "-w\t--webapps\t\t动态库所在路径，默认为工作目录下的webapps目录" << std::endl;
            std::cout << "-r\t--root-url\t\t根路径，即访问ip:port的路径,默认为/root/" << std::endl;
            std::cout << "\t--ban-threshold\t\t自动封禁阈值，需与--ban-window同时设置才启用" << std::endl;
            std::cout << "\t--ban-window\t\t自动封禁统计窗口秒数，需与--ban-threshold同时设置才启用" << std::endl;
            std::cout << "\t--trusted-proxy\t\t可信代理IP或CIDR，可重复指定，未指定时拒绝代理头" << std::endl;
#ifdef USE_REDIS
            std::cout << "-i\t--redis-ip\t\tredis的ip地址，默认为127.0.0.1" << std::endl;
            std::cout << "-P\t--redis-port\t\tredis的端口，默认为6379" << std::endl;
            std::cout << "-u\t--redis-username\tredis的用户名，默认为空" << std::endl;
            std::cout << "\t--redis-passwd\t\tredis的密码，默认为空" << std::endl;
            std::cout << "-m\t--redis-min-idle\tredis连接池的最小空闲数" << std::endl;
            std::cout << "-M\t--redis-max-idle\tredis连接池的最大空闲数" << std::endl;
            std::cout << "-c\t--redis-max-count\tredis连接池的最大数量" << std::endl;
#endif // USE_REDIS
            std::cout << "-h\t--help\t\t\t查看帮助" << std::endl;
            exit(0);
        default:
            std::cerr << "参数非法，输入-h或--help查看帮助" << std::endl;
            exit(1);
        }
    }

    if (!ipv4_ && !ipv6_) {
        ipv4_ = ipv6_ = true;
    }
    if (ban_threshold_ < 0) {
        ban_threshold_ = 0;
    }
    if (ban_window_ < 0) {
        ban_window_ = 0;
    }
    if ((ban_threshold_ > 0) != (ban_window_ > 0)) {
        std::cerr << "自动封禁需同时设置 --ban-threshold 和 --ban-window，已禁用" << std::endl;
        ban_threshold_ = ban_window_ = 0;
    }
    if (work_dir_.length() == 0) {
        char *buf = get_current_dir_name();
        work_dir_ = buf;
        free(buf);
    } else if (work_dir_.front() != '/') {
        std::cerr << "工作路径需为绝对路径" << std::endl;
        exit(1);
    }
    if (work_dir_.back() != '/') {
        work_dir_.push_back('/');
    }

    if (webapps_path_.length() == 0) {
        webapps_path_ = work_dir_ + "webapps/";
    } else {
        if (webapps_path_.front() != '/') {
            webapps_path_ = work_dir_ + webapps_path_;
        }
        if (webapps_path_.back() != '/') {
            webapps_path_.push_back('/');
        }
    }

    if (root_url_.length() == 0) {
        root_url_ = "/root/";
    } else {
        if (root_url_.front() != '/') {
            root_url_.insert(root_url_.begin(), '/');
        }
        if (root_url_.back() != '/') {
            root_url_.push_back('/');
        }
    }
}

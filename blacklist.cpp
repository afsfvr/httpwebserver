#include "blacklist.h"
#include "util.h"

BlackList *BlackList::getInstance() {
    // 使用 new 且不注册析构，规避静态对象生存期与 atexit 钩子的顺序问题
    static BlackList *instance = new BlackList;
    return instance;
}

BlackList::BlackList() {}

bool BlackList::isLocal(const std::string &ip) {
    return ip == "localhost" || ip == "::1" || ip == "127.0.0.1";
}

bool BlackList::add(const std::string & ip, bool persist) {
    std::string trimmed = util::trim(ip);
    if (trimmed.length() == 0) return false;
    if (isLocal(trimmed)) return false;
    std::lock_guard<std::mutex> persist_lock(persist_mutex_);
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        auto iter = black_list_.insert(trimmed);
        if (! iter.second) return false; // 已存在，无需重复保存
    }
    if (persist) {
        appendLocked(trimmed);
    }
    return true;
}

void BlackList::remove(const std::string & ip, bool persist) {
    std::lock_guard<std::mutex> persist_lock(persist_mutex_);
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        int ret = black_list_.erase(ip);
        if (ret <= 0) return;
    }
    if (persist) {
        saveLocked();
    }
}

void BlackList::load() {
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        black_list_.clear();
    }
    std::ifstream fin(file_);
    if (!fin.is_open()) {
        SPDLOG_WARN("无法打开黑名单文件{}: {}", file_, std::strerror(errno));
        return;
    }

    std::string ip;
    while (std::getline(fin, ip)) {
        std::string trimmed = util::trim(ip);
        if (trimmed.length() != 0) {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            black_list_.insert(trimmed);
        }
    }
    SPDLOG_DEBUG("加载黑名单完成，共计{}个ip", black_list_.size());
    fin.close();
}

void BlackList::save() {
    std::lock_guard<std::mutex> persist_lock(persist_mutex_);
    saveLocked();
}

void BlackList::appendLocked(const std::string & ip) {
    int fd = open(file_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        SPDLOG_WARN("无法打开黑名单文件{}进行追加: {}", file_, std::strerror(errno));
        return;
    }
    std::string line = ip;
    line.push_back('\n');
    size_t written = 0;
    while (written < line.size()) {
        ssize_t ret = write(fd, line.data() + written, line.size() - written);
        if (ret < 0) {
            if (errno == EINTR) continue;
            SPDLOG_WARN("追加黑名单文件{}失败: {}", file_, std::strerror(errno));
            break;
        }
        if (ret == 0) {
            SPDLOG_WARN("追加黑名单文件{}失败: 写入0字节", file_);
            break;
        }
        written += static_cast<size_t>(ret);
    }
    close(fd);
}

void BlackList::saveLocked() {
    const std::string tmp_file = file_ + ".tmp";
    std::ofstream fout(tmp_file, std::ofstream::out | std::ofstream::trunc);
    if (! fout.is_open()) {
        SPDLOG_WARN("无法写入黑名单临时文件{}: {}", tmp_file, std::strerror(errno));
        return;
    }

    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        for (const auto &ip : black_list_) {
            fout << ip << "\n";
        }
    }
    fout.close();
    if (! fout) {
        SPDLOG_WARN("写入黑名单临时文件{}失败: {}", tmp_file, std::strerror(errno));
        std::remove(tmp_file.c_str());
        return;
    }
    if (std::rename(tmp_file.c_str(), file_.c_str()) != 0) {
        SPDLOG_WARN("替换黑名单文件{}失败: {}", file_, std::strerror(errno));
        std::remove(tmp_file.c_str());
        return;
    }
    SPDLOG_DEBUG("保存黑名单完成");
}

bool BlackList::contains(const std::string & ip) {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return black_list_.find(ip) != black_list_.end();
}

bool BlackList::recordAbnormal(const std::string & ip, int threshold, int window) {
    if (threshold <= 0 || window <= 0) return false;
    std::string trimmed = util::trim(ip);
    if (trimmed.length() == 0 || isLocal(trimmed)) return false;
    if (contains(trimmed)) return false;

    const auto now = Clock::now();
    const auto window_duration = std::chrono::seconds(window);
    bool banned = false;
    int count = 0;
    {
        std::lock_guard<std::mutex> lock(counter_mutex_);
        if (now - last_cleanup_ >= window_duration) {
            for (auto iter = counters_.begin(); iter != counters_.end();) {
                if (now - iter->second.start >= window_duration) {
                    iter = counters_.erase(iter);
                } else {
                    ++iter;
                }
            }
            last_cleanup_ = now;
        }

        auto &counter = counters_[trimmed];
        if (counter.count == 0 || now - counter.start >= window_duration) {
            counter.count = 1;
            counter.start = now;
        } else {
            ++counter.count;
        }
        count = counter.count;
        if (counter.count >= threshold) {
            counters_.erase(trimmed);
            banned = true;
        }
    }

    if (banned) {
        SPDLOG_WARN("ip {} 在{}秒内异常请求达到{}次，自动加入黑名单", trimmed, window, threshold);
        add(trimmed, true);
    } else {
        SPDLOG_INFO("ip {} 上报异常请求，当前计数 {}/{}，统计窗口 {} 秒", trimmed, count, threshold, window);
    }
    return banned;
}

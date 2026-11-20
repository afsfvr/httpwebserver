#ifndef BLACKLIST_H_
#define BLACKLIST_H_

class BlackList {
public:
    BlackList(const BlackList&) = delete;
    BlackList& operator=(const BlackList&) = delete;
    static BlackList* getInstance();
    void load();
    void save();
    bool add(const std::string &ip, bool persist = true);
    void remove(const std::string &ip, bool persist = true);
    bool contains(const std::string &ip);
    bool recordAbnormal(const std::string &ip, int threshold, int window);
private:
    BlackList();
    static bool isLocal(const std::string &ip);
    void appendLocked(const std::string &ip);
    void saveLocked();

    using Clock = std::chrono::steady_clock;
    struct AbnormalCounter {
        int count{ 0 };
        Clock::time_point start;
    };

    std::unordered_set<std::string> black_list_;
    std::unordered_map<std::string, AbnormalCounter> counters_;
    mutable std::shared_mutex mutex_;
    std::mutex counter_mutex_;
    std::mutex persist_mutex_;
    Clock::time_point last_cleanup_;
    const std::string file_ = "black.txt";
};

#endif // BLACKLIST_H_

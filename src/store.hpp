// In-memory keyspace with strings, lists and hashes, TTLs and Redis command semantics.
#pragma once
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <random>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "resp.hpp"

namespace kv {

using Clock = std::chrono::steady_clock;
using List = std::deque<std::string>;
using Hash = std::unordered_map<std::string, std::string>;

struct Entry {
    std::variant<std::string, List, Hash> value;
    int64_t expireAtMs = -1;  // absolute ms since epoch, -1 = no expiry
};

class Store {
public:
    // Executes one command. `isWrite` is set when the command modified data (for AOF logging).
    std::string execute(const Command& cmd, bool* isWrite = nullptr);

    // Redis-style active expiry: sample random keys with a TTL and delete expired ones.
    // Returns the number of keys removed.
    size_t activeExpireCycle(size_t sample = 20);

    size_t size() const { return data_.size(); }
    uint64_t totalCommands() const { return totalCommands_; }
    uint64_t expiredKeys() const { return expiredKeys_; }

    // Clock injection makes TTL logic unit-testable without sleeping.
    std::function<int64_t()> nowMs = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();
    };

private:
    std::unordered_map<std::string, Entry> data_;
    std::vector<std::string> volatileKeys_;  // keys that may carry a TTL (for sampling)
    std::mt19937 rng_{42};
    uint64_t totalCommands_ = 0;
    uint64_t expiredKeys_ = 0;

    Entry* lookup(const std::string& key);  // lazy expiry happens here
    void setExpire(Entry& e, const std::string& key, int64_t atMs);

    template <typename T>
    T* getAs(const std::string& key, std::string& err, bool create);
};

bool globMatch(const char* pattern, const char* str);

}  // namespace kv

#include "store.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <unordered_set>

namespace kv {

namespace {
const char* kWrongType = "WRONGTYPE Operation against a key holding the wrong kind of value";
const char* kNotInt = "ERR value is not an integer or out of range";
const char* kSyntax = "ERR syntax error";

std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::toupper(c); });
    return s;
}

bool toInt(const std::string& s, long long& out) {
    if (s.empty() || s.size() > 20) return false;
    size_t used = 0;
    try { out = std::stoll(s, &used); } catch (...) { return false; }
    return used == s.size();
}

std::string wrongArgs(const std::string& name) {
    return resp::error("ERR wrong number of arguments for '" + name + "' command");
}
}  // namespace

bool globMatch(const char* p, const char* s) {
    while (*p) {
        if (*p == '*') {
            while (*p == '*') ++p;
            if (!*p) return true;
            for (; *s; ++s) if (globMatch(p, s)) return true;
            return false;
        }
        if (!*s) return false;
        if (*p != '?' && *p != *s) return false;
        ++p, ++s;
    }
    return !*s;
}

Entry* Store::lookup(const std::string& key) {
    auto it = data_.find(key);
    if (it == data_.end()) return nullptr;
    if (it->second.expireAtMs >= 0 && it->second.expireAtMs <= nowMs()) {
        data_.erase(it);
        ++expiredKeys_;
        return nullptr;
    }
    return &it->second;
}

void Store::setExpire(Entry& e, const std::string& key, int64_t atMs) {
    if (e.expireAtMs < 0 && atMs >= 0) volatileKeys_.push_back(key);
    e.expireAtMs = atMs;
}

template <typename T>
T* Store::getAs(const std::string& key, std::string& err, bool create) {
    Entry* e = lookup(key);
    if (!e) {
        if (!create) return nullptr;
        e = &data_[key];
        e->value = T{};
    }
    if (auto* v = std::get_if<T>(&e->value)) return v;
    err = resp::error(kWrongType);
    return nullptr;
}

size_t Store::activeExpireCycle(size_t sample) {
    size_t removed = 0;
    int64_t now = nowMs();
    for (size_t i = 0; i < sample && !volatileKeys_.empty(); ++i) {
        size_t idx = std::uniform_int_distribution<size_t>(0, volatileKeys_.size() - 1)(rng_);
        std::string key = volatileKeys_[idx];
        auto it = data_.find(key);
        bool drop = it == data_.end() || it->second.expireAtMs < 0;
        if (!drop && it->second.expireAtMs <= now) {
            data_.erase(it);
            ++expiredKeys_;
            ++removed;
            drop = true;
        }
        if (drop) {  // swap-remove from the sampling pool
            volatileKeys_[idx] = volatileKeys_.back();
            volatileKeys_.pop_back();
        }
    }
    return removed;
}

std::string Store::execute(const Command& cmd, bool* isWrite) {
    if (isWrite) *isWrite = false;
    if (cmd.empty()) return resp::error("ERR empty command");
    ++totalCommands_;
    const std::string name = upper(cmd[0]);
    const size_t argc = cmd.size();
    auto markWrite = [&] { if (isWrite) *isWrite = true; };
    std::string err;

    // ---------------------------------------------------------------- connection / server
    if (name == "PING") return argc > 1 ? resp::bulk(cmd[1]) : resp::simple("PONG");
    if (name == "ECHO") return argc == 2 ? resp::bulk(cmd[1]) : wrongArgs("echo");
    if (name == "DBSIZE") return resp::integer(static_cast<long long>(data_.size()));
    if (name == "COMMAND") return resp::array({});  // lets redis-cli connect cleanly
    if (name == "FLUSHALL" || name == "FLUSHDB") {
        data_.clear();
        volatileKeys_.clear();
        markWrite();
        return resp::ok();
    }

    // ---------------------------------------------------------------- strings
    if (name == "SET") {
        if (argc < 3) return wrongArgs("set");
        int64_t expireAt = -1;
        bool nx = false, xx = false, keepTtl = false;
        for (size_t i = 3; i < argc; ++i) {
            std::string opt = upper(cmd[i]);
            long long n;
            if ((opt == "EX" || opt == "PX") && i + 1 < argc) {
                if (!toInt(cmd[++i], n) || n <= 0) return resp::error("ERR invalid expire time in 'set' command");
                expireAt = nowMs() + (opt == "EX" ? n * 1000 : n);
            } else if (opt == "NX") nx = true;
            else if (opt == "XX") xx = true;
            else if (opt == "KEEPTTL") keepTtl = true;
            else return resp::error(kSyntax);
        }
        if (nx && xx) return resp::error(kSyntax);
        Entry* existing = lookup(cmd[1]);
        if ((nx && existing) || (xx && !existing)) return resp::nil();
        int64_t oldTtl = existing ? existing->expireAtMs : -1;
        Entry& e = data_[cmd[1]];
        e.value = cmd[2];
        e.expireAtMs = -1;
        setExpire(e, cmd[1], keepTtl ? oldTtl : expireAt);
        markWrite();
        return resp::ok();
    }
    if (name == "GET") {
        if (argc != 2) return wrongArgs("get");
        Entry* e = lookup(cmd[1]);
        if (!e) return resp::nil();
        if (auto* s = std::get_if<std::string>(&e->value)) return resp::bulk(*s);
        return resp::error(kWrongType);
    }
    if (name == "MSET") {
        if (argc < 3 || argc % 2 == 0) return wrongArgs("mset");
        for (size_t i = 1; i < argc; i += 2) data_[cmd[i]] = Entry{cmd[i + 1], -1};
        markWrite();
        return resp::ok();
    }
    if (name == "MGET") {
        if (argc < 2) return wrongArgs("mget");
        std::string out = "*" + std::to_string(argc - 1) + "\r\n";
        for (size_t i = 1; i < argc; ++i) {
            Entry* e = lookup(cmd[i]);
            auto* s = e ? std::get_if<std::string>(&e->value) : nullptr;
            out += s ? resp::bulk(*s) : resp::nil();
        }
        return out;
    }
    if (name == "INCR" || name == "DECR" || name == "INCRBY" || name == "DECRBY") {
        bool by = name.size() == 6;
        if (argc != (by ? 3u : 2u)) return wrongArgs(cmd[0]);
        long long delta = 1;
        if (by && !toInt(cmd[2], delta)) return resp::error(kNotInt);
        if (name[0] == 'D') delta = -delta;
        Entry* e = lookup(cmd[1]);
        long long cur = 0;
        if (e) {
            auto* s = std::get_if<std::string>(&e->value);
            if (!s) return resp::error(kWrongType);
            if (!toInt(*s, cur)) return resp::error(kNotInt);
        }
        if ((delta > 0 && cur > LLONG_MAX - delta) || (delta < 0 && cur < LLONG_MIN - delta))
            return resp::error("ERR increment or decrement would overflow");
        cur += delta;
        if (e) e->value = std::to_string(cur);
        else data_[cmd[1]] = Entry{std::to_string(cur), -1};
        markWrite();
        return resp::integer(cur);
    }

    // ---------------------------------------------------------------- keys
    if (name == "DEL" || name == "UNLINK") {
        if (argc < 2) return wrongArgs("del");
        long long n = 0;
        for (size_t i = 1; i < argc; ++i) if (lookup(cmd[i])) { data_.erase(cmd[i]); ++n; }
        if (n) markWrite();
        return resp::integer(n);
    }
    if (name == "EXISTS") {
        if (argc < 2) return wrongArgs("exists");
        long long n = 0;
        for (size_t i = 1; i < argc; ++i) n += lookup(cmd[i]) != nullptr;
        return resp::integer(n);
    }
    if (name == "EXPIRE" || name == "PEXPIRE") {
        if (argc != 3) return wrongArgs(cmd[0]);
        long long n;
        if (!toInt(cmd[2], n)) return resp::error(kNotInt);
        Entry* e = lookup(cmd[1]);
        if (!e) return resp::integer(0);
        if (n <= 0) { data_.erase(cmd[1]); markWrite(); return resp::integer(1); }
        setExpire(*e, cmd[1], nowMs() + (name == "EXPIRE" ? n * 1000 : n));
        markWrite();
        return resp::integer(1);
    }
    if (name == "PEXPIREAT") {  // used internally by the AOF so TTLs survive restarts exactly
        long long at;
        if (argc != 3 || !toInt(cmd[2], at)) return resp::error(kSyntax);
        Entry* e = lookup(cmd[1]);
        if (!e) return resp::integer(0);
        setExpire(*e, cmd[1], at);
        markWrite();
        return resp::integer(1);
    }
    if (name == "PERSIST") {
        if (argc != 2) return wrongArgs("persist");
        Entry* e = lookup(cmd[1]);
        if (!e || e->expireAtMs < 0) return resp::integer(0);
        e->expireAtMs = -1;
        markWrite();
        return resp::integer(1);
    }
    if (name == "TTL" || name == "PTTL") {
        if (argc != 2) return wrongArgs(cmd[0]);
        Entry* e = lookup(cmd[1]);
        if (!e) return resp::integer(-2);
        if (e->expireAtMs < 0) return resp::integer(-1);
        long long ms = e->expireAtMs - nowMs();
        return resp::integer(name == "TTL" ? (ms + 999) / 1000 : ms);
    }
    if (name == "TYPE") {
        if (argc != 2) return wrongArgs("type");
        Entry* e = lookup(cmd[1]);
        if (!e) return resp::simple("none");
        static const char* names[] = {"string", "list", "hash"};
        return resp::simple(names[e->value.index()]);
    }
    if (name == "KEYS") {
        if (argc != 2) return wrongArgs("keys");
        std::vector<std::string> out;
        int64_t now = nowMs();
        for (const auto& [k, e] : data_)
            if ((e.expireAtMs < 0 || e.expireAtMs > now) && globMatch(cmd[1].c_str(), k.c_str())) out.push_back(k);
        std::sort(out.begin(), out.end());
        return resp::array(out);
    }

    // ---------------------------------------------------------------- lists
    if (name == "LPUSH" || name == "RPUSH") {
        if (argc < 3) return wrongArgs(cmd[0]);
        List* l = getAs<List>(cmd[1], err, true);
        if (!l) return err;
        for (size_t i = 2; i < argc; ++i) name[0] == 'L' ? l->push_front(cmd[i]) : l->push_back(cmd[i]);
        markWrite();
        return resp::integer(static_cast<long long>(l->size()));
    }
    if (name == "LPOP" || name == "RPOP") {
        if (argc != 2) return wrongArgs(cmd[0]);
        List* l = getAs<List>(cmd[1], err, false);
        if (!l) return err.empty() ? resp::nil() : err;
        std::string v = name[0] == 'L' ? l->front() : l->back();
        name[0] == 'L' ? l->pop_front() : l->pop_back();
        if (l->empty()) data_.erase(cmd[1]);  // Redis deletes empty aggregates
        markWrite();
        return resp::bulk(v);
    }
    if (name == "LLEN") {
        if (argc != 2) return wrongArgs("llen");
        List* l = getAs<List>(cmd[1], err, false);
        if (!l) return err.empty() ? resp::integer(0) : err;
        return resp::integer(static_cast<long long>(l->size()));
    }
    if (name == "LRANGE") {
        long long start, stop;
        if (argc != 4) return wrongArgs("lrange");
        if (!toInt(cmd[2], start) || !toInt(cmd[3], stop)) return resp::error(kNotInt);
        List* l = getAs<List>(cmd[1], err, false);
        if (!l) return err.empty() ? resp::array({}) : err;
        long long n = static_cast<long long>(l->size());
        if (start < 0) start = std::max(0LL, n + start);
        if (stop < 0) stop = n + stop;
        stop = std::min(stop, n - 1);
        std::vector<std::string> out;
        for (long long i = start; i <= stop; ++i) out.push_back((*l)[static_cast<size_t>(i)]);
        return resp::array(out);
    }

    // ---------------------------------------------------------------- hashes
    if (name == "HSET") {
        if (argc < 4 || argc % 2) return wrongArgs("hset");
        Hash* h = getAs<Hash>(cmd[1], err, true);
        if (!h) return err;
        long long added = 0;
        for (size_t i = 2; i < argc; i += 2) added += h->insert_or_assign(cmd[i], cmd[i + 1]).second;
        markWrite();
        return resp::integer(added);
    }
    if (name == "HGET") {
        if (argc != 3) return wrongArgs("hget");
        Hash* h = getAs<Hash>(cmd[1], err, false);
        if (!h) return err.empty() ? resp::nil() : err;
        auto it = h->find(cmd[2]);
        return it == h->end() ? resp::nil() : resp::bulk(it->second);
    }
    if (name == "HDEL") {
        if (argc < 3) return wrongArgs("hdel");
        Hash* h = getAs<Hash>(cmd[1], err, false);
        if (!h) return err.empty() ? resp::integer(0) : err;
        long long n = 0;
        for (size_t i = 2; i < argc; ++i) n += static_cast<long long>(h->erase(cmd[i]));
        if (h->empty()) data_.erase(cmd[1]);
        if (n) markWrite();
        return resp::integer(n);
    }
    if (name == "HGETALL") {
        if (argc != 2) return wrongArgs("hgetall");
        Hash* h = getAs<Hash>(cmd[1], err, false);
        if (!h) return err.empty() ? resp::array({}) : err;
        std::vector<std::pair<std::string, std::string>> kvs(h->begin(), h->end());
        std::sort(kvs.begin(), kvs.end());
        std::vector<std::string> out;
        for (auto& [k, v] : kvs) { out.push_back(k); out.push_back(v); }
        return resp::array(out);
    }

    --totalCommands_;
    return resp::error("ERR unknown command '" + cmd[0] + "'");
}

}  // namespace kv

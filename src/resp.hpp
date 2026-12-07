// RESP2 (REdis Serialization Protocol) incremental parser and encoder.
// Handles partial reads: feed bytes as they arrive, pull complete commands out.
#pragma once
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace kv {

using Command = std::vector<std::string>;

class RespParser {
public:
    void feed(std::string_view data) { buf_.append(data); }

    // Returns the next complete command, std::nullopt if more bytes are needed.
    // Sets error() on malformed input.
    std::optional<Command> next() {
        if (pos_ >= buf_.size()) { compact(); return std::nullopt; }
        size_t p = pos_;
        std::optional<Command> cmd = buf_[p] == '*' ? parseArray(p) : parseInline(p);
        if (cmd) pos_ = p;
        compact();
        return cmd;
    }

    bool error() const { return !error_.empty(); }
    const std::string& errorMessage() const { return error_; }
    size_t buffered() const { return buf_.size() - pos_; }

private:
    std::string buf_;
    size_t pos_ = 0;
    std::string error_;
    static constexpr long long kMaxBulk = 512LL * 1024 * 1024;  // same limit as Redis
    static constexpr long long kMaxArgs = 1024 * 1024;

    void compact() {
        if (pos_ > 4096 && pos_ * 2 > buf_.size()) { buf_.erase(0, pos_); pos_ = 0; }
    }

    // Reads an integer line starting at p (after the type byte). Advances p past CRLF.
    bool readInt(size_t& p, long long& out) {
        size_t end = buf_.find("\r\n", p);
        if (end == std::string::npos) return false;
        try {
            size_t used = 0;
            out = std::stoll(buf_.substr(p, end - p), &used);
            if (used != end - p) throw std::invalid_argument("trailing");
        } catch (...) {
            error_ = "Protocol error: invalid length";
            return false;
        }
        p = end + 2;
        return true;
    }

    std::optional<Command> parseArray(size_t& p) {
        size_t q = p + 1;
        long long n;
        if (!readInt(q, n)) return std::nullopt;
        if (n < 0 || n > kMaxArgs) { error_ = "Protocol error: invalid multibulk length"; return std::nullopt; }
        Command cmd;
        cmd.reserve(static_cast<size_t>(n));
        for (long long i = 0; i < n; ++i) {
            if (q >= buf_.size()) return std::nullopt;
            if (buf_[q] != '$') { error_ = "Protocol error: expected '$'"; return std::nullopt; }
            ++q;
            long long len;
            if (!readInt(q, len)) return std::nullopt;
            if (len < 0 || len > kMaxBulk) { error_ = "Protocol error: invalid bulk length"; return std::nullopt; }
            if (buf_.size() < q + static_cast<size_t>(len) + 2) return std::nullopt;
            cmd.emplace_back(buf_, q, static_cast<size_t>(len));
            q += static_cast<size_t>(len) + 2;
        }
        p = q;
        return cmd;
    }

    // Inline commands ("PING\r\n") so you can talk to the server with telnet/nc.
    std::optional<Command> parseInline(size_t& p) {
        size_t end = buf_.find('\n', p);
        if (end == std::string::npos) return std::nullopt;
        std::string line = buf_.substr(p, end - p);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        p = end + 1;
        Command cmd;
        std::string cur;
        for (char c : line) {
            if (c == ' ' || c == '\t') { if (!cur.empty()) { cmd.push_back(std::move(cur)); cur.clear(); } }
            else cur += c;
        }
        if (!cur.empty()) cmd.push_back(std::move(cur));
        return cmd;
    }
};

namespace resp {
inline std::string simple(std::string_view s) { return "+" + std::string(s) + "\r\n"; }
inline std::string error(std::string_view s) { return "-" + std::string(s) + "\r\n"; }
inline std::string integer(long long v) { return ":" + std::to_string(v) + "\r\n"; }
inline std::string bulk(std::string_view s) {
    return "$" + std::to_string(s.size()) + "\r\n" + std::string(s) + "\r\n";
}
inline std::string nil() { return "$-1\r\n"; }
inline std::string ok() { return "+OK\r\n"; }
inline std::string array(const std::vector<std::string>& items) {
    std::string out = "*" + std::to_string(items.size()) + "\r\n";
    for (const auto& i : items) out += bulk(i);
    return out;
}
inline std::string encodeCommand(const Command& c) { return array(c); }
}  // namespace resp

}  // namespace kv

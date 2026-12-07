// KVStore server: single-threaded epoll event loop (the same design Redis uses),
// non-blocking sockets, pipelining, append-only-file persistence and active TTL expiry.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>

#include "resp.hpp"
#include "store.hpp"

namespace {

volatile sig_atomic_t g_stop = 0;
void onSignal(int) { g_stop = 1; }

struct Options {
    int port = 6380;
    std::string aofPath = "appendonly.aof";
    bool aof = true;
    std::string fsync = "everysec";  // always | everysec | no
};

struct Client {
    int fd;
    kv::RespParser parser;
    std::string out;
};

class AppendOnlyFile {
public:
    bool open(const std::string& path, const std::string& policy) {
        policy_ = policy;
        fd_ = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        return fd_ >= 0;
    }
    void append(const kv::Command& cmd) {
        buf_ += kv::resp::encodeCommand(cmd);
        if (policy_ == "always") flush(true);
    }
    void flush(bool sync) {
        if (fd_ < 0 || buf_.empty()) return;
        ssize_t n = ::write(fd_, buf_.data(), buf_.size());
        if (n > 0) buf_.erase(0, static_cast<size_t>(n));
        if (sync && policy_ != "no") ::fdatasync(fd_);
    }
    ~AppendOnlyFile() { flush(true); if (fd_ >= 0) ::close(fd_); }

private:
    int fd_ = -1;
    std::string buf_, policy_;
};

// Replays the AOF to rebuild the dataset after a restart.
size_t loadAof(const std::string& path, kv::Store& store) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return 0;
    std::string data((std::istreambuf_iterator<char>(in)), {});
    kv::RespParser p;
    p.feed(data);
    size_t n = 0;
    while (auto cmd = p.next()) { store.execute(*cmd); ++n; }
    if (p.buffered()) std::cerr << "warning: AOF has a truncated tail (" << p.buffered() << " bytes ignored)\n";
    return n;
}

// Rewrites relative TTL commands into absolute ones so replay restores the exact expiry time.
kv::Command toAofForm(const kv::Command& cmd, kv::Store& store) {
    std::string name = cmd[0];
    for (auto& c : name) c = static_cast<char>(toupper(c));
    if ((name == "EXPIRE" || name == "PEXPIRE") && cmd.size() == 3) {
        long long n = std::stoll(cmd[2]);
        long long at = store.nowMs() + (name == "EXPIRE" ? n * 1000 : n);
        return {"PEXPIREAT", cmd[1], std::to_string(at)};
    }
    return cmd;
}

int makeListener(int port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); exit(1); }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) { perror("bind"); exit(1); }
    if (listen(fd, 511) < 0) { perror("listen"); exit(1); }
    return fd;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--port") opt.port = std::stoi(val());
        else if (a == "--aof-file") opt.aofPath = val();
        else if (a == "--no-aof") opt.aof = false;
        else if (a == "--fsync") opt.fsync = val();
        else { std::cerr << "usage: kvstore [--port 6380] [--aof-file F] [--fsync always|everysec|no] [--no-aof]\n"; return 1; }
    }
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    signal(SIGPIPE, SIG_IGN);

    kv::Store store;
    AppendOnlyFile aof;
    if (opt.aof) {
        auto t0 = std::chrono::steady_clock::now();
        size_t replayed = loadAof(opt.aofPath, store);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (replayed) std::cout << "Loaded " << store.size() << " keys from AOF (" << replayed << " commands, " << ms << " ms)\n";
        if (!aof.open(opt.aofPath, opt.fsync)) { perror("open AOF"); return 1; }
    }

    int lfd = makeListener(opt.port);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = lfd;
    epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &ev);
    std::unordered_map<int, std::unique_ptr<Client>> clients;
    std::cout << "KVStore listening on port " << opt.port << (opt.aof ? " (AOF: " + opt.fsync + ")" : "") << std::endl;

    auto lastCron = std::chrono::steady_clock::now();
    auto lastFsync = lastCron;
    epoll_event events[256];
    char buf[16 * 1024];

    auto closeClient = [&](int fd) {
        epoll_ctl(ep, EPOLL_CTL_DEL, fd, nullptr);
        ::close(fd);
        clients.erase(fd);
    };
    auto flushOut = [&](Client& c) {
        while (!c.out.empty()) {
            ssize_t n = ::write(c.fd, c.out.data(), c.out.size());
            if (n > 0) { c.out.erase(0, static_cast<size_t>(n)); continue; }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            return false;
        }
        epoll_event e{};
        e.events = EPOLLIN | (c.out.empty() ? 0u : static_cast<uint32_t>(EPOLLOUT));
        e.data.fd = c.fd;
        epoll_ctl(ep, EPOLL_CTL_MOD, c.fd, &e);
        return true;
    };

    while (!g_stop) {
        int n = epoll_wait(ep, events, 256, 100);  // 100 ms tick drives the cron below
        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            if (fd == lfd) {
                while (true) {
                    int cfd = accept4(lfd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (cfd < 0) break;
                    int one = 1;
                    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    epoll_event ce{};
                    ce.events = EPOLLIN;
                    ce.data.fd = cfd;
                    epoll_ctl(ep, EPOLL_CTL_ADD, cfd, &ce);
                    clients[cfd] = std::make_unique<Client>(Client{cfd, {}, {}});
                }
                continue;
            }
            auto it = clients.find(fd);
            if (it == clients.end()) continue;
            Client& c = *it->second;
            bool alive = true;
            if (events[i].events & EPOLLIN) {
                while (true) {
                    ssize_t r = ::read(fd, buf, sizeof buf);
                    if (r > 0) { c.parser.feed({buf, static_cast<size_t>(r)}); continue; }
                    if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) alive = false;
                    break;
                }
                // Pipelining: execute every complete command in the buffer, reply in order.
                while (auto cmd = c.parser.next()) {
                    if (cmd->empty()) continue;
                    bool write = false;
                    c.out += store.execute(*cmd, &write);
                    if (write && opt.aof) aof.append(toAofForm(*cmd, store));
                }
                if (c.parser.error()) { c.out += kv::resp::error(c.parser.errorMessage()); flushOut(c); alive = false; }
            }
            if (alive && !flushOut(c)) alive = false;
            if (!alive) closeClient(fd);
        }

        auto now = std::chrono::steady_clock::now();
        if (now - lastCron >= std::chrono::milliseconds(100)) {
            // Redis' algorithm: keep sampling while >25% of the sample was expired.
            while (store.activeExpireCycle(20) > 5) {}
            if (opt.aof) aof.flush(false);
            lastCron = now;
        }
        if (opt.aof && opt.fsync == "everysec" && now - lastFsync >= std::chrono::seconds(1)) {
            aof.flush(true);
            lastFsync = now;
        }
    }
    std::cout << "\nShutting down, " << store.size() << " keys in memory, " << store.totalCommands() << " commands served\n";
    for (auto& [fd, _] : clients) ::close(fd);
    ::close(lfd);
    return 0;
}

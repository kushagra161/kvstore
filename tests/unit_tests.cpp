// Dependency-free unit tests for the RESP parser and the store.
#include <cstdio>
#include <string>

#include "../src/resp.hpp"
#include "../src/store.hpp"

static int g_pass = 0, g_fail = 0;
#define CHECK_EQ(a, b)                                                                     \
    do {                                                                                   \
        auto _a = (a);                                                                     \
        auto _b = (b);                                                                     \
        if (_a == _b) ++g_pass;                                                            \
        else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #a " == " #b); } \
    } while (0)

using kv::Command;
using namespace kv::resp;

static std::string run(kv::Store& s, Command c) { return s.execute(c); }

static void testParser() {
    kv::RespParser p;
    p.feed("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$5\r\nhel");  // partial bulk string
    CHECK_EQ(p.next().has_value(), false);
    p.feed("lo\r\n*1\r\n$4\r\nPING\r\n");               // rest + a pipelined second command
    auto c1 = p.next();
    CHECK_EQ(c1.has_value(), true);
    CHECK_EQ((*c1)[2], std::string("hello"));
    CHECK_EQ((*p.next())[0], std::string("PING"));
    CHECK_EQ(p.next().has_value(), false);

    kv::RespParser bin;  // binary-safe: value with CRLF inside
    bin.feed("*2\r\n$4\r\nECHO\r\n$4\r\na\r\nb\r\n");
    CHECK_EQ((*bin.next())[1], std::string("a\r\nb"));

    kv::RespParser inl;
    inl.feed("SET  name   kushagra\r\n");
    auto c = inl.next();
    CHECK_EQ(c->size(), 3u);
    CHECK_EQ((*c)[2], std::string("kushagra"));

    kv::RespParser bad;
    bad.feed("*1\r\n$abc\r\n");
    bad.next();
    CHECK_EQ(bad.error(), true);
}

static void testStrings() {
    kv::Store s;
    CHECK_EQ(run(s, {"PING"}), simple("PONG"));
    CHECK_EQ(run(s, {"set", "a", "1"}), ok());
    CHECK_EQ(run(s, {"GET", "a"}), bulk("1"));
    CHECK_EQ(run(s, {"GET", "missing"}), nil());
    CHECK_EQ(run(s, {"SET", "a", "2", "NX"}), nil());
    CHECK_EQ(run(s, {"SET", "b", "2", "XX"}), nil());
    CHECK_EQ(run(s, {"INCR", "a"}), integer(2));
    CHECK_EQ(run(s, {"INCRBY", "a", "10"}), integer(12));
    CHECK_EQ(run(s, {"DECR", "counter"}), integer(-1));
    CHECK_EQ(run(s, {"SET", "s", "abc"}), ok());
    CHECK_EQ(run(s, {"INCR", "s"}).rfind("-ERR value is not an integer", 0), 0u);
    CHECK_EQ(run(s, {"SET", "max", "9223372036854775807"}), ok());
    CHECK_EQ(run(s, {"INCR", "max"}).rfind("-ERR increment", 0), 0u);
    CHECK_EQ(run(s, {"MSET", "x", "1", "y", "2"}), ok());
    CHECK_EQ(run(s, {"MGET", "x", "nope", "y"}), std::string("*3\r\n$1\r\n1\r\n$-1\r\n$1\r\n2\r\n"));
    CHECK_EQ(run(s, {"DEL", "x", "y", "nope"}), integer(2));
    CHECK_EQ(run(s, {"GET"}).rfind("-ERR wrong number", 0), 0u);
    CHECK_EQ(run(s, {"FOO"}).rfind("-ERR unknown command", 0), 0u);
}

static void testExpiry() {
    kv::Store s;
    long long now = 1'000'000;
    s.nowMs = [&] { return now; };
    run(s, {"SET", "session", "abc", "EX", "10"});
    CHECK_EQ(run(s, {"TTL", "session"}), integer(10));
    now += 9'500;
    CHECK_EQ(run(s, {"GET", "session"}), bulk("abc"));
    now += 600;
    CHECK_EQ(run(s, {"GET", "session"}), nil());  // lazy expiry
    CHECK_EQ(run(s, {"TTL", "session"}), integer(-2));

    run(s, {"SET", "k", "v"});
    CHECK_EQ(run(s, {"TTL", "k"}), integer(-1));
    CHECK_EQ(run(s, {"EXPIRE", "k", "5"}), integer(1));
    CHECK_EQ(run(s, {"PERSIST", "k"}), integer(1));
    CHECK_EQ(run(s, {"TTL", "k"}), integer(-1));

    // Active expiry removes keys nobody reads again.
    for (int i = 0; i < 100; ++i) run(s, {"SET", "tmp" + std::to_string(i), "x", "PX", "100"});
    now += 200;
    size_t removed = 0;
    for (int i = 0; i < 50 && removed < 100; ++i) removed += s.activeExpireCycle(20);
    CHECK_EQ(removed, 100u);
    CHECK_EQ(s.size(), 1u);  // only "k" left
}

static void testListsHashesTypes() {
    kv::Store s;
    CHECK_EQ(run(s, {"RPUSH", "q", "a", "b", "c"}), integer(3));
    CHECK_EQ(run(s, {"LPUSH", "q", "z"}), integer(4));
    CHECK_EQ(run(s, {"LRANGE", "q", "0", "-1"}), array({"z", "a", "b", "c"}));
    CHECK_EQ(run(s, {"LRANGE", "q", "-2", "100"}), array({"b", "c"}));
    CHECK_EQ(run(s, {"LPOP", "q"}), bulk("z"));
    CHECK_EQ(run(s, {"RPOP", "q"}), bulk("c"));
    CHECK_EQ(run(s, {"LLEN", "q"}), integer(2));
    run(s, {"LPOP", "q"});
    run(s, {"LPOP", "q"});
    CHECK_EQ(run(s, {"EXISTS", "q"}), integer(0));  // empty list removed

    CHECK_EQ(run(s, {"HSET", "user:1", "name", "Kushagra", "course", "BCA"}), integer(2));
    CHECK_EQ(run(s, {"HSET", "user:1", "course", "BCA Cloud"}), integer(0));
    CHECK_EQ(run(s, {"HGET", "user:1", "course"}), bulk("BCA Cloud"));
    CHECK_EQ(run(s, {"HGETALL", "user:1"}), array({"course", "BCA Cloud", "name", "Kushagra"}));
    CHECK_EQ(run(s, {"TYPE", "user:1"}), simple("hash"));
    CHECK_EQ(run(s, {"GET", "user:1"}).rfind("-WRONGTYPE", 0), 0u);
    CHECK_EQ(run(s, {"LPUSH", "user:1", "x"}).rfind("-WRONGTYPE", 0), 0u);

    run(s, {"SET", "user:2", "x"});
    run(s, {"SET", "order:1", "x"});
    CHECK_EQ(run(s, {"KEYS", "user:*"}), array({"user:1", "user:2"}));
    CHECK_EQ(kv::globMatch("h?llo*", "hello world"), true);
    CHECK_EQ(kv::globMatch("h?llo", "hllo"), false);
}

int main() {
    testParser();
    testStrings();
    testExpiry();
    testListsHashesTypes();
    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

# KVStore — A Redis-Compatible In-Memory Database in C++17

A key-value database server that speaks the **Redis protocol (RESP)**, so the official `redis-cli`, `redis-benchmark` and any Redis client library can talk to it. It is built on the same architecture as Redis: a **single-threaded epoll event loop** with non-blocking sockets, **pipelining**, **append-only-file persistence** and **lazy + active key expiry**.

```
$ ./build/kvstore --port 6380
KVStore listening on port 6380 (AOF: everysec)

$ redis-cli -p 6380
127.0.0.1:6380> SET session:42 "kushagra" EX 60
OK
127.0.0.1:6380> TTL session:42
(integer) 60
127.0.0.1:6380> HSET user:1 name Kushagra course BCA
(integer) 2
127.0.0.1:6380> RPUSH jobs build test deploy
(integer) 3
```

## Performance
Measured with the official `redis-benchmark` (50 clients) on a cloud VM:

| Test | Requests/sec | p50 latency |
|---|---|---|
| SET | ~95,000 | 0.26 ms |
| GET | ~91,000 | 0.29 ms |
| SET, pipelined (16 per request) | ~1,090,000 | 0.54 ms |
| GET, pipelined (16 per request) | ~1,270,000 | 0.37 ms |

```bash
redis-benchmark -p 6380 -t set,get -n 200000 -c 50 -q
redis-benchmark -p 6380 -t set,get -n 1000000 -c 50 -P 16 -q
```

## Architecture
```
 clients ──TCP──▶ epoll_wait (100 ms tick)
                     │
       ┌─────────────┴───────────────┐
  readable socket                 timer tick ("cron")
       │                               │
  RespParser (incremental,        active expiry: sample 20 TTL keys,
  handles partial reads,          repeat while >25% were expired
  pipelined commands)             AOF buffer flush / fsync (everysec)
       │
  Store::execute ──▶ reply buffer ──▶ non-blocking write (EPOLLOUT if the socket is full)
       │
  write command? ──▶ AOF append (EXPIRE rewritten to absolute PEXPIREAT)
```

| Part | Details |
|---|---|
| Protocol | RESP2 arrays + bulk strings (binary safe), inline commands for telnet/nc, input limits (512 MB bulk, 1M args) |
| Data types | strings, lists (`std::deque`), hashes (`std::unordered_map`) stored in a `std::variant` |
| Expiry | lazy (checked on every access) + active (randomised sampling, Redis' algorithm), so memory is freed even for keys nobody reads again |
| Persistence | append-only file with `always`, `everysec` or `no` fsync policies, replayed on startup; tolerates a truncated tail after a crash; TTLs stored as absolute times so they survive restarts correctly |
| Robustness | overflow-checked `INCR`, `WRONGTYPE` errors, malformed protocol closes only that client, `SIGPIPE` ignored, graceful shutdown on SIGTERM |

## Commands
`PING ECHO SET(EX/PX/NX/XX/KEEPTTL) GET MSET MGET INCR INCRBY DECR DECRBY DEL UNLINK EXISTS EXPIRE PEXPIRE PERSIST TTL PTTL TYPE KEYS(glob) DBSIZE FLUSHALL LPUSH RPUSH LPOP RPOP LLEN LRANGE HSET HGET HDEL HGETALL`

## Build, test and run
```bash
cmake -S . -B build && cmake --build build -j
./build/unit_tests                    # 55 checks: parser edge cases, commands, TTL with a fake clock
tests/integration.sh ./build/kvstore  # 16 end-to-end tests with the real redis-cli
./build/kvstore --port 6380 --fsync everysec
```
Sanitizer build (AddressSanitizer + UBSan); all tests pass clean:
```bash
cmake -S . -B build-asan -DSANITIZE=ON -DCMAKE_BUILD_TYPE=Debug && cmake --build build-asan
```

Integration tests cover: pipelining 10k commands, TTL expiry, active expiry freeing 2,000 unread keys (checked with `DBSIZE`), AOF restore after restart including exact TTLs, and a garbage-protocol client being disconnected while the server stays healthy.

## Run in Docker
```bash
docker build -t kvstore . && docker run -p 6380:6380 -v kvdata:/data kvstore
```

## Ideas for the future
AOF rewrite/compaction, LRU eviction with `maxmemory`, leader–follower replication, and sharding with consistent hashing.

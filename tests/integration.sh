#!/usr/bin/env bash
# End-to-end tests using the official redis-cli as the client.
# Usage: tests/integration.sh [path/to/kvstore]
set -u
BIN=${1:-./build/kvstore}
PORT=6399
DIR=$(mktemp -d)
AOF="$DIR/test.aof"
pass=0; fail=0
cli() { redis-cli -p $PORT "$@"; }
check() { if [ "$2" == "$3" ]; then echo "  PASS  $1"; pass=$((pass+1)); else echo "  FAIL  $1 (expected '$2', got '$3')"; fail=$((fail+1)); fi; }
start() { "$BIN" --port $PORT --aof-file "$AOF" --fsync always >"$DIR/server.log" 2>&1 & PID=$!; for _ in $(seq 50); do cli PING >/dev/null 2>&1 && return; sleep 0.1; done; echo "server failed to start"; cat "$DIR/server.log"; exit 1; }
stop() { kill -TERM $PID; wait $PID 2>/dev/null; }

echo "KVStore integration tests (client: $(redis-cli --version))"
start
check "PING" "PONG" "$(cli PING)"
check "SET/GET" "hello" "$(cli SET greeting hello >/dev/null; cli GET greeting)"
check "binary-safe value with spaces" "a b  c" "$(cli SET sp 'a b  c' >/dev/null; cli GET sp)"
check "INCR counter" "3" "$(cli INCR visits >/dev/null; cli INCR visits >/dev/null; cli INCR visits)"
check "List RPUSH/LRANGE" "$(printf 'job1\njob2')" "$(cli RPUSH jobs job1 job2 >/dev/null; cli LRANGE jobs 0 -1)"
check "Hash HSET/HGET" "BCA" "$(cli HSET student name Kushagra course BCA >/dev/null; cli HGET student course)"
check "WRONGTYPE error" "WRONGTYPE Operation against a key holding the wrong kind of value" "$(cli GET jobs)"

cli SET shortlived x PX 300 >/dev/null
sleep 0.5
check "TTL expiry (PX 300)" "" "$(cli GET shortlived)"

# 2,000 keys with a 200 ms TTL that nobody reads again: the active expiry cycle must remove them.
base=$(cli DBSIZE)
for i in $(seq 2000); do echo "SET temp:$i v PX 1500"; done | cli --pipe >/dev/null
check "2000 TTL keys stored" "$((base+2000))" "$(cli DBSIZE)"
sleep 3
check "Active expiry frees memory of unread keys (DBSIZE)" "$base" "$(cli DBSIZE)"

# Pipelining: 10,000 commands in one write.
for i in $(seq 10000); do echo "SET pipe:$i $i"; done | cli --pipe >/dev/null
check "Pipelining 10k commands" "10000" "$(cli GET pipe:10000)"

cli SET persisted "survives restart" >/dev/null
cli EXPIRE persisted 100 >/dev/null
stop
start
check "AOF persistence across restart" "survives restart" "$(cli GET persisted)"
ttl=$(cli TTL persisted)
check "TTL restored from AOF (absolute time)" "true" "$([ "$ttl" -gt 90 ] && [ "$ttl" -le 100 ] && echo true || echo false)"
check "Data restored from AOF" "10000" "$(cli DBSIZE | awk '{print ($1>=10000)?10000:$1}')"

check "Garbage protocol closes connection" "true" "$(printf '*1\r\n$xyz\r\n' | timeout 2 nc -q1 127.0.0.1 $PORT | grep -q 'Protocol error' && echo true || echo false)"
check "Server still healthy afterwards" "PONG" "$(cli PING)"
stop

echo; echo "$pass passed, $fail failed"
rm -rf "$DIR"
[ "$fail" -eq 0 ]

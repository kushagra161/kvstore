FROM gcc:13 AS build
RUN apt-get update && apt-get install -y --no-install-recommends cmake && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j && ./build/unit_tests

FROM debian:bookworm-slim
RUN useradd -r -u 10001 kv && mkdir /data && chown kv /data
COPY --from=build /src/build/kvstore /usr/local/bin/kvstore
USER kv
WORKDIR /data
EXPOSE 6380
CMD ["kvstore", "--port", "6380", "--aof-file", "/data/appendonly.aof"]

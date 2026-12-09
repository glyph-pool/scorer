# syntax=docker/dockerfile:1.7

# ---- build stage -----------------------------------------------------------
FROM debian:bookworm-slim AS build

ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install --yes --no-install-recommends \
        build-essential \
        ca-certificates \
        cmake \
        git \
        ninja-build \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src

COPY CMakeLists.txt CMakePresets.json ./
COPY cmake/ ./cmake/
COPY include/ ./include/
COPY src/ ./src/

RUN cmake --preset release -DCMAKE_INSTALL_PREFIX=/opt/glyph-scorer \
    && cmake --build --preset release --parallel \
    && cmake --install build/release

# ---- runtime stage ---------------------------------------------------------
FROM debian:bookworm-slim AS runtime

ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install --yes --no-install-recommends \
        ca-certificates \
        curl \
        libstdc++6 \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system --gid 10001 glyph \
    && useradd --system --uid 10001 --gid glyph \
        --home-dir /nonexistent --shell /usr/sbin/nologin glyph

COPY --from=build /opt/glyph-scorer/ /opt/glyph-scorer/

ENV PATH=/opt/glyph-scorer/bin:$PATH

USER 10001:10001

EXPOSE 4100

# The service answers GET /healthz with 200 and a JSON body once it is live.
# While the process is starting (including the first random-pool derivation),
# the healthcheck stays unhealthy until the HTTP listener responds.
HEALTHCHECK --interval=30s --timeout=3s --start-period=20s --retries=3 \
    CMD ["curl", "--fail", "--silent", "--show-error", "--max-time", "2", "http://127.0.0.1:4100/healthz"]

CMD ["glyph-scorer", "serve", "--listen", "0.0.0.0:4100"]

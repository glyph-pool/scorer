# syntax=docker/dockerfile:1.7

# ---- build stage -----------------------------------------------------------
FROM debian:bookworm-slim AS build

ARG DEBIAN_FRONTEND=noninteractive
ARG GIT_SHA=000000000000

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
COPY third_party/ ./third_party/

RUN cmake --preset release \
        -DCMAKE_INSTALL_PREFIX=/opt/glyph-scorer \
        -DGLYPH_SCORER_GIT_SHA="${GIT_SHA}" \
    && cmake --build --preset release --parallel \
    && cmake --install build/release

# ---- runtime stage ---------------------------------------------------------
FROM debian:bookworm-slim AS runtime

ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install --yes --no-install-recommends \
        ca-certificates \
        libstdc++6 \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system --gid 10001 glyph \
    && useradd --system --uid 10001 --gid glyph \
        --home-dir /nonexistent --shell /usr/sbin/nologin glyph

COPY --from=build /opt/glyph-scorer/ /opt/glyph-scorer/

ENV PATH=/opt/glyph-scorer/bin:$PATH \
    LD_LIBRARY_PATH=/opt/glyph-scorer/lib

USER 10001:10001

EXPOSE 4100

# Health is served by the scorer itself; no curl dependency in the image.
HEALTHCHECK --interval=30s --timeout=3s --start-period=20s --retries=3 \
    CMD ["glyph-scorer", "healthcheck", "--url", "http://127.0.0.1:4100/healthz"]

CMD ["glyph-scorer", "serve", "--listen", "0.0.0.0:4100"]

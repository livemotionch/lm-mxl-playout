# syntax=docker/dockerfile:1
# Image layout matches the sibling MXL media functions:
# web UI, then a build stage that pins MXL, then a runtime image.
ARG MXL_REF=218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7

FROM node:22-bookworm AS webui
WORKDIR /web
COPY web/package.json web/package-lock.json ./
RUN npm ci --no-fund --no-audit
COPY web/ ./
RUN npm run build

FROM ubuntu:24.04 AS build
ARG MXL_REF
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build git ca-certificates pkg-config \
        libfreetype6-dev libavcodec-dev libavformat-dev libavfilter-dev libavutil-dev \
        libswscale-dev libswresample-dev nlohmann-json3-dev uuid-dev \
        ffmpeg \
    && rm -rf /var/lib/apt/lists/*

COPY . /src
COPY --from=webui /web/dist /src/web/dist
WORKDIR /src
# FetchContent pulls MXL at the pin recorded in CMakeLists.txt (MXL_REF is the
# image label; the CMake pin is the build pin and must stay the same commit).
# UNIT_TESTS=0 skips the unit tests (Livemotion's image builds: build and a smoke test only).
ARG UNIT_TESTS=1
RUN cmake -S /src -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_SHARED_LIBS=OFF \
    && cmake --build /tmp/build -j"$(nproc)" \
    && if [ "${UNIT_TESTS}" = 1 ]; then /tmp/build/player_tests; fi

FROM ubuntu:24.04 AS runtime
ARG MXL_REF
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates ffmpeg libfreetype6 \
    && rm -rf /var/lib/apt/lists/* \
    && if ! getent passwd 1000 >/dev/null; then \
         useradd --uid 1000 --no-create-home --shell /usr/sbin/nologin mxl; \
       fi \
    # A new named volume takes the owner of its mount point: the library and the
    # configuration must be writable by uid 1000.
    && mkdir -p /data/library /config && chown 1000:1000 /data/library /config

COPY --from=build /tmp/build/lm-mxl-playout /usr/local/bin/lm-mxl-playout
COPY --from=build /src/web/dist /usr/local/share/lm-mxl-playout/web
COPY --from=build /src/assets/fonts /usr/local/share/lm-mxl-playout/fonts

# GPU decoding (PLAYER_HW_DECODE): run with `--gpus all` (NVIDIA container toolkit); `video`
# mounts libnvcuvid, `compute` libcuda. Ubuntu's FFmpeg loads both at run time (ffnvcodec), so
# without a GPU the image runs as before and decodes on the CPU.
ENV PLAYER_WEB_ROOT=/usr/local/share/lm-mxl-playout/web \
    PLAYER_FONT_DIR=/usr/local/share/lm-mxl-playout/fonts \
    NVIDIA_DRIVER_CAPABILITIES=compute,video,utility
LABEL io.dmf.mxl.revision="${MXL_REF}"
LABEL org.opencontainers.image.title="lm-mxl-playout"
LABEL org.opencontainers.image.description="MXL media playout: clips and playlists, cue and take, cut/mix/dip"
LABEL org.opencontainers.image.licenses="MIT"
USER 1000:1000
EXPOSE 8130/tcp 3282/tcp
ENTRYPOINT ["/usr/local/bin/lm-mxl-playout"]

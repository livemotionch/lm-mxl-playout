# syntax=docker/dockerfile:1
# Image layout matches the sibling MXL media functions:
# web UI, then a build stage that pins MXL, then a runtime image.
# The GPU conversion kernel (PLAYER_GPU_FLOWS) is built in a stage of its own with the CUDA
# toolkit; the build stage embeds it and the runtime has no CUDA toolkit (the driver's libcuda
# comes with --gpus). ARGs used in FROM must precede the first FROM.
ARG MXL_REF=218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7
ARG CUDA_IMAGE=nvidia/cuda:12.8.2-devel-ubuntu24.04

FROM node:22-bookworm AS webui
WORKDIR /web
COPY web/package.json web/package-lock.json ./
RUN npm ci --no-fund --no-audit
COPY web/ ./
RUN npm run build

# src/gpuconv.cu to a fatbin: cubins for Pascal to Ada (sm 61/75/86/89) and PTX for newer GPUs.
FROM ${CUDA_IMAGE} AS kernel
ARG GPU_GENCODE="-gencode=arch=compute_61,code=sm_61 -gencode=arch=compute_75,code=sm_75 -gencode=arch=compute_86,code=sm_86 -gencode=arch=compute_89,code=[sm_89,compute_89]"
COPY src/gpuconv.cu src/gpuconv_math.h /k/
RUN nvcc -fatbin -O3 ${GPU_GENCODE} -o /k/gpuconv.fatbin /k/gpuconv.cu

FROM ubuntu:24.04 AS build
ARG MXL_REF
# libmxl-gpu (livemotionch/mxl-gpu, the library only): the playout loads it at run time to fill
# its flows' GPU copies.
ARG MXL_GPU_REF=v0.2.0
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build git ca-certificates pkg-config \
        libfreetype6-dev libavcodec-dev libavformat-dev libavfilter-dev libavutil-dev \
        libswscale-dev libswresample-dev nlohmann-json3-dev uuid-dev \
        ffmpeg \
    && rm -rf /var/lib/apt/lists/*
RUN git clone --depth 1 --branch ${MXL_GPU_REF} https://github.com/livemotionch/mxl-gpu.git /tmp/mxl-gpu \
    && cmake -S /tmp/mxl-gpu -B /tmp/mxl-gpu/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DMXL_GPU_BUILD_AGENT=OFF -DMXL_GPU_BUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX=/opt/mxl-gpu \
    && cmake --build /tmp/mxl-gpu/build && cmake --install /tmp/mxl-gpu/build \
    && test -e /opt/mxl-gpu/lib/libmxl-gpu.so.0

COPY . /src
COPY --from=kernel /k/gpuconv.fatbin /tmp/gpuconv.fatbin
COPY --from=webui /web/dist /src/web/dist
WORKDIR /src
# FetchContent pulls MXL at the pin recorded in CMakeLists.txt (MXL_REF is the
# image label; the CMake pin is the build pin and must stay the same commit).
# UNIT_TESTS=0 skips the unit tests (Livemotion's image builds: build and a smoke test only).
ARG UNIT_TESTS=1
RUN cmake -S /src -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_SHARED_LIBS=OFF -DPLAYER_GPU_FATBIN=/tmp/gpuconv.fatbin \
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
COPY --from=build /opt/mxl-gpu/lib/libmxl-gpu.so* /usr/local/lib/
RUN ldconfig
COPY --from=build /src/web/dist /usr/local/share/lm-mxl-playout/web
COPY --from=build /src/assets/fonts /usr/local/share/lm-mxl-playout/fonts

# GPU decoding (PLAYER_HW_DECODE) and GPU copies of the flows (PLAYER_GPU_FLOWS): run with
# `--gpus all` (NVIDIA container toolkit); `video` mounts libnvcuvid, `compute` libcuda. Ubuntu's
# FFmpeg, libmxl-gpu and the playout load them at run time, so without a GPU the image runs as
# before and decodes and writes on the CPU.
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

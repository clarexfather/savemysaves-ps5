FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
ENV PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
ENV PATH="${PS5_PAYLOAD_SDK}/bin:${PATH}"

RUN apt-get update && apt-get install -y --no-install-recommends \
    bash make git ca-certificates curl wget unzip \
    clang-18 lld-18 llvm-18 gcc libc6-dev xxd \
    socat cmake ninja-build meson pkg-config python3 python3-pyelftools \
    && rm -rf /var/lib/apt/lists/*

# 1. Install PS5 Payload SDK (pinned release v0.50)
RUN wget -q https://github.com/ps5-payload-dev/sdk/releases/download/v0.50/ps5-payload-sdk.zip -O /tmp/sdk.zip \
    && unzip -q -d /opt /tmp/sdk.zip \
    && rm -f /tmp/sdk.zip

# 2. Build and install mbedTLS 3.6.2 LTS (TLS 1.2/1.3 + SHA-256 for Google Drive HTTPS)
RUN git clone --depth 1 --branch v3.6.2 https://github.com/Mbed-TLS/mbedtls.git /tmp/mbedtls \
    && cd /tmp/mbedtls && git submodule update --init --depth 1 \
    && prospero-cmake -S /tmp/mbedtls -B /tmp/mbedtls/build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_FLAGS="-O3 -march=znver2" \
        -DENABLE_TESTING=OFF \
        -DENABLE_PROGRAMS=OFF \
        -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
        -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
    && cmake --build /tmp/mbedtls/build -j$(nproc) \
    && cmake --install /tmp/mbedtls/build \
    && rm -rf /tmp/mbedtls

WORKDIR /work

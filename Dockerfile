FROM ps5-dev:latest

ENV PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
ENV PATH="${PS5_PAYLOAD_SDK}/bin:${PATH}"

RUN apt-get update && apt-get install -y --no-install-recommends \
    ninja-build python3-pip \
    && rm -rf /var/lib/apt/lists/*

# 1. Build and install SDL2 (ps5-payload-dev port with VideoOut + DualSense Pad)
RUN git clone --depth 1 https://github.com/ps5-payload-dev/SDL.git /tmp/sdl2 \
    && prospero-cmake -S /tmp/sdl2 -B /tmp/sdl2/build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DSDL_STATIC=ON \
        -DSDL_SHARED=OFF \
        -DSDL_TEST=OFF \
        -DSDL_AUDIO=OFF \
        -DSDL_HAPTIC=OFF \
        -DSDL_SENSOR=OFF \
        -DSDL_POWER=OFF \
        -DSDL_OPENGL=OFF \
        -DSDL_OPENGLES=OFF \
        -DSDL_VULKAN=OFF \
    && cmake --build /tmp/sdl2/build -j$(nproc) \
    && cmake --install /tmp/sdl2/build \
    && rm -rf /tmp/sdl2

# 2. Build and install mbedTLS 3.6 LTS (TLS 1.2/1.3 + SHA-256 + Base64 for Google Drive HTTPS)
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

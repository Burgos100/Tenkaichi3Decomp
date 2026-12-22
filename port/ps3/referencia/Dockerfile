# The PC reference: the 64-bit Linux build (clang, 4-byte game pointers: the same front end as the PS3 build) with no
# window. On top of bt3-ps3, which has clang 22 and its Python bindings; adds SDL3 (console only: no video or audio
# back end is needed) and the shader compiler undefined.py calls.
#   docker build -t bt3-ref port/ps3/referencia        (run.sh does this)
FROM bt3-ps3
RUN apt-get update && apt-get install -y --no-install-recommends cmake ninja-build glslang-tools \
    && rm -rf /var/lib/apt/lists/*
ARG SDL_VERSION=3.4.12
RUN curl -fsSL -o /tmp/sdl.tar.gz https://github.com/libsdl-org/SDL/releases/download/release-${SDL_VERSION}/SDL3-${SDL_VERSION}.tar.gz \
    && tar -xzf /tmp/sdl.tar.gz -C /tmp \
    && cmake -S /tmp/SDL3-${SDL_VERSION} -B /tmp/sdl-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local \
             -DSDL_UNIX_CONSOLE_BUILD=ON -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF \
    && cmake --build /tmp/sdl-build -j4 && cmake --install /tmp/sdl-build && ldconfig \
    && rm -rf /tmp/sdl.tar.gz /tmp/SDL3-${SDL_VERSION} /tmp/sdl-build
# compiler cache for the iterations: kept in the bt3-ref-cache volume (inside.sh)
RUN apt-get update && apt-get install -y --no-install-recommends ccache && rm -rf /var/lib/apt/lists/* \
    && mkdir /opt/ccache && for c in gcc g++ clang; do ln -s /usr/bin/ccache /opt/ccache/$c; done
ENV CCACHE_DIR=/cache/ccache

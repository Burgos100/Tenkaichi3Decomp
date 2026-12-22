# The system the PS3 build runs in: the ps3dev toolchain (PPU gcc, PSL1GHT) and LLVM 22, the version ptr32.py,
# irfix.py and lower271.cpp are written against.
#   docker build -t bt3-ps3 port/ps3/docker
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl gnupg build-essential gcc-multilib python3 git \
    && curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key | gpg --dearmor -o /usr/share/keyrings/llvm.gpg \
    && echo "deb [signed-by=/usr/share/keyrings/llvm.gpg] http://apt.llvm.org/noble/ llvm-toolchain-noble-22 main" > /etc/apt/sources.list.d/llvm.list \
    && apt-get update && apt-get install -y --no-install-recommends clang-22 llvm-22-dev libclang-22-dev python3-clang-22 \
    && for t in clang opt llc llvm-config; do ln -s /usr/bin/$t-22 /usr/local/bin/$t; done \
    && rm -rf /var/lib/apt/lists/*
RUN curl -fsSL -o /tmp/ps3dev.tar.gz https://github.com/ps3dev/ps3dev/releases/download/nightly-2026-11-16/ps3dev-linux-X64.tar.gz \
    && echo "1d4a518cd0afc05dd75246d71ca016d8f8aa918ba3ec452ba92b865137afe054  /tmp/ps3dev.tar.gz" | sha256sum -c \
    && tar -xzf /tmp/ps3dev.tar.gz -C /usr/local && rm /tmp/ps3dev.tar.gz \
    && test -x /usr/local/ps3dev/ppu/bin/ppu-gcc
# sprxlinker needs it
RUN apt-get update && apt-get install -y --no-install-recommends libelf1t64 && rm -rf /var/lib/apt/lists/*
ENV PS3DEV=/usr/local/ps3dev PSL1GHT=/usr/local/ps3dev
ENV PATH=/usr/local/ps3dev/bin:/usr/local/ps3dev/ppu/bin:/usr/local/ps3dev/spu/bin:$PATH
WORKDIR /src

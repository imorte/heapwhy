# Development and test image. Works natively on arm64 and x86-64 hosts.
#
# Debian forky ships LLVM 22, the first release that emits
# DW_AT_LLVM_alloc_type, in its main archive.
FROM debian:forky-slim

RUN printf 'Acquire::Retries "3";\nAcquire::http::Timeout "20";\n' > /etc/apt/apt.conf.d/80-net \
    && apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates git python3 cmake ninja-build ccache \
      gcc g++ gdb libc6-dbg \
      libdw-dev libelf-dev elfutils \
      clang-22 lld-22 llvm-22 libclang-rt-22-dev \
      libc++-22-dev libc++abi-22-dev \
    && rm -rf /var/lib/apt/lists/* \
    && ln -s /usr/bin/clang-22 /usr/local/bin/clang \
    && ln -s /usr/bin/clang++-22 /usr/local/bin/clang++ \
    && ln -s /usr/bin/llvm-dwarfdump-22 /usr/local/bin/llvm-dwarfdump

# Cross toolchain and user-mode emulator for the *other* architecture, so both
# x86-64 and aarch64 cores can be produced and tested on any host.
RUN set -eu; case "$(dpkg --print-architecture)" in \
      arm64) pkgs="g++-x86-64-linux-gnu libc6-dbg:amd64 libstdc++6:amd64"; dpkg --add-architecture amd64 ;; \
      amd64) pkgs="g++-aarch64-linux-gnu libc6-dbg:arm64 libstdc++6:arm64"; dpkg --add-architecture arm64 ;; \
    esac; \
    apt-get update; apt-get install -y --no-install-recommends $pkgs qemu-user pkgconf; \
    rm -rf /var/lib/apt/lists/*

WORKDIR /src

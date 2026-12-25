# Logos build environment — Ubuntu 26.04 + the distribution's STOCK
# LLVM/MLIR 22 toolchain (no apt.llvm.org, no Jenny fork).
#
# This image carries only the build dependencies; the Logos source tree is
# bind-mounted at build time so the heavy apt layer stays cached across
# iterations:
#
#   docker build -t logos-build-env -f docker/Dockerfile.builder docker
#   docker run --rm -v "$PWD":/src -w /src logos-build-env \
#       cmake -S . -B build-stock -G Ninja \
#             -DCMAKE_C_COMPILER=clang-22 -DCMAKE_CXX_COMPILER=clang++-22
#
# A self-contained image that builds + installs logosc from a clean checkout
# is docker/Dockerfile.
FROM ubuntu:26.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        # stock LLVM/MLIR 22 — straight from the Ubuntu 26.04 repos
        clang-22 lld-22 llvm-22-dev libmlir-22-dev mlir-22-tools \
        # C++23 standard library: libstdc++ (26.04's default g++ carries <print>
        # etc.), NOT libc++, because the stock LLVM/MLIR/sqlite archives are
        # built against libstdc++ and the ABI must match.
        g++ \
        # build system
        cmake ninja-build pkg-config \
        # third-party libraries Logos links against
        liburing-dev zlib1g-dev libzstd-dev \
        # misc
        ca-certificates git \
    && rm -rf /var/lib/apt/lists/*

# Make the unsuffixed names resolve to the stock-22 toolchain.
RUN update-alternatives --install /usr/bin/clang   clang   /usr/bin/clang-22   100 \
 && update-alternatives --install /usr/bin/clang++ clang++ /usr/bin/clang++-22 100 \
 && update-alternatives --install /usr/bin/ld.lld  ld.lld  /usr/bin/ld.lld-22  100

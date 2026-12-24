# Build the toolchain once. The project is mounted read-only at run time.
FROM ubuntu:26.04
ARG LLVM_SERIES=23
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    ca-certificates curl gpg g++ cmake ninja-build python3 libedit-dev zlib1g-dev libzstd-dev patchelf git openssl
RUN set -eu; \
    curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key -o /tmp/key.asc; \
    gpg --show-keys --with-colons /tmp/key.asc | grep '^fpr:::::::::6084F3CF814B57C1CF12EFD515CF4D18AF4F7421:'; \
    gpg --dearmor </tmp/key.asc >/usr/share/keyrings/llvm.gpg; \
    echo "deb [signed-by=/usr/share/keyrings/llvm.gpg] https://apt.llvm.org/resolute/ llvm-toolchain-resolute-${LLVM_SERIES} main" >/etc/apt/sources.list.d/llvm.list; \
    apt-get update -qq; \
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "llvm-${LLVM_SERIES}-dev"; \
    "llvm-config-${LLVM_SERIES}" --version
USER ubuntu
WORKDIR /home/ubuntu

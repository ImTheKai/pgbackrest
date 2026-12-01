####################################################################################################################################
# Windows Build Environment
#
# Cross compiles pgBackRest for Windows x86-64 and packages it as an MSI. The compiler is llvm-mingw (clang targeting the Universal
# C Runtime that is part of Windows 10 and later). Libraries are the static builds from the MSYS2 CLANG64 environment, which uses
# the same compiler and runtime. All downloads are pinned and verified so the build is reproducible.
#
# See build/windows/build.sh.
####################################################################################################################################
FROM ubuntu:26.04

ENV DEBIAN_FRONTEND=noninteractive

# wixl (msitools) builds the MSI
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl meson msitools ninja-build pkgconf python3 python3-yaml wixl xz-utils zstd \
    && rm -rf /var/lib/apt/lists/*

# Compiler
ARG LLVM_MINGW=20261117
ARG LLVM_MINGW_SHA256=e7a15a49a2ea95e9f3d8a9d0cfabe5052a4b10fb4777cc54de5a8c27b64bb701

RUN curl -sSfLo /tmp/llvm-mingw.tar.xz https://github.com/mstorsjo/llvm-mingw/releases/download/${LLVM_MINGW}/\
llvm-mingw-${LLVM_MINGW}-ucrt-ubuntu-22.04-x86_64.tar.xz \
    && echo "${LLVM_MINGW_SHA256}  /tmp/llvm-mingw.tar.xz" | sha256sum -c - \
    && tar -xJf /tmp/llvm-mingw.tar.xz -C /opt && mv /opt/llvm-mingw-* /opt/llvm-mingw && rm /tmp/llvm-mingw.tar.xz

ENV PATH=/opt/llvm-mingw/bin:$PATH

# Libraries are installed into the compiler sysroot so they are found without extra search paths. pkg-config files refer to the
# MSYS2 prefix (/clang64) so that path is linked to the sysroot.
ARG MSYS2_PACKAGES="\
    bzip2-1.0.8-4:bee14f4d52c1d58b59a17eb8953f1f4361689798d15709966a3d35ef7ce52dcf \
    gettext-runtime-1.0-1:6f22a64727816c9d9c8289bac9493a3c50691da678de22489d0545114568bb90 \
    libiconv-1.19.1-1:8d16ca846553838f36ea4098dc543e0261bc248f77228d6765f3419a2dfd48da \
    libssh2-1.11.1-4:552b6217119aa949303375f70c0e1fe84be4ea12dcc2ff4dbe1becbdee056b85 \
    libsystre-1.0.2-3:0158a1f32f17d8b68ad7f813df41dfbd453d7120c078326f5a4a328fb7eb1d4a \
    libtre-0.9.0-2:ce8b27b32545029dd072fb481ae0427f3b8ef34128f9a6b9c12fdbd1c85f5c47 \
    libxml2-2.15.4-3:10fecf310113c94e1c318b54a42647b58d6d9df4cfa5673de56a5a7ad1f7af18 \
    lz4-1.11.1-2:1df75c3fabf7ceb6137deca7b93617097545f75cfa8b959a505655547a5605df \
    openssl-4.1.0-1:5d8e2a70399c854284f1ad695cdda68cc60b57953725e643a4d43315634c7f3f \
    postgresql-18.7-2:e9655098b6a16f1099900c6f44ba54d03a5a8bb498798fd1a1ee7f855f6015a6 \
    zlib-1.4-2:346b9f1fec4339ed3a7ca0280de060bdfe8e52294193331c40629ca741a9b109 \
    zstd-1.6.0-1:2b277df2602e6e862800c261b0bc7fd479b00cc51e20bb2123191536ab10605e"

RUN SYSROOT=/opt/llvm-mingw/x86_64-w64-mingw32 && mkdir /tmp/msys2 && cd /tmp/msys2 \
    && for package in ${MSYS2_PACKAGES}; do \
        file="mingw-w64-clang-x86_64-${package%%:*}-any.pkg.tar.zst" \
        && curl -sSfLO "https://repo.msys2.org/mingw/clang64/${file}" \
        && echo "${package##*:}  ${file}" | sha256sum -c - \
        && tar --zstd -xf "${file}" clang64/include clang64/lib \
        || exit 1; \
    done \
    && cp -a clang64/include/. ${SYSROOT}/include/ && cp -a clang64/lib/*.a ${SYSROOT}/lib/ \
    && mkdir -p ${SYSROOT}/lib/pkgconfig && cp -a clang64/lib/pkgconfig/. ${SYSROOT}/lib/pkgconfig/ \
    && ln -s ${SYSROOT} /clang64 && rm -rf /tmp/msys2

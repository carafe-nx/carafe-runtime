FROM debian:trixie@sha256:2dc419c6d7fe3dad0a2f9fd469c34cc90b0f9ba642d8fde837fe3d7d34a0e7f1 AS dxwrapper

ARG MSVC_WINE_REVISION=514f8ea34842cd6d831804d0e9658d3a32870ae1

RUN apt-get update && \
    apt-get install -y --no-install-recommends wine wine64 python3 msitools ca-certificates git procps rsync && \
    rm -rf /var/lib/apt/lists/*

RUN WINEDLLOVERRIDES="mscoree,mshtml=" wine wineboot --init && wineserver -w

RUN git clone -q https://github.com/mstorsjo/msvc-wine.git /tmp/msvc-wine && \
    git -C /tmp/msvc-wine checkout -q "$MSVC_WINE_REVISION" && \
    cd /tmp/msvc-wine && \
    PYTHONUNBUFFERED=1 ./vsdownload.py --accept-license --major 17 --msvc-version 17.14 --sdk-version 10.0.26100 \
        --architecture x86 --dest /opt/msvc && \
    ./install.sh /opt/msvc && \
    cp msvcenv-native.sh /opt/msvc/ && \
    rm -rf /tmp/msvc-wine

ENV PATH="/opt/msvc/bin/x86:${PATH}"
WORKDIR /build

FROM mstorsjo/llvm-mingw:20260505@sha256:974eec0b217e2a97cca35d7418741be32a55880010620937497a2a78e73cd482 AS llvm_mingw

FROM ghcr.io/autorunhq/switch-dev:2026.10.01@sha256:2f1c7e14e601cbeedb5d5235ba2ac8f7083a044dccedc8542fc157b2d7899d41 AS runtime

COPY --from=llvm_mingw /opt/llvm-mingw /opt/llvm-mingw

RUN dkp-pacman -Rdd --noconfirm switch-sdl2 switch-sdl2_gfx switch-sdl2_image \
        switch-sdl2_mixer switch-sdl2_net switch-sdl2_ttf && \
    rm -f /opt/devkitpro/portlibs/switch/include/usbhsfs.h \
        /opt/devkitpro/portlibs/switch/lib/libusbhsfs.a && \
    rm -rf /opt/devkitpro/portlibs/switch/share/licenses/libusbhsfs

ENV PATH="/opt/llvm-mingw/bin:${PATH}"
WORKDIR /build

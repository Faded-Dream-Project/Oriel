#!/bin/sh
# CI dependency installer, shared by every distribution job (the
# Makefile probes what it needs; these are the full development sets).
# Debian/Ubuntu via apt, Fedora via dnf, Arch via pacman.  One font
# package each: the Xft behaviour test needs fontconfig to resolve at
# least one real face.
set -e

if command -v apt-get >/dev/null 2>&1; then
    apt-get update -qq
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        libwayland-dev libegl1-mesa-dev libgl1-mesa-dev \
        libx11-dev libxext-dev libxcursor-dev libxft-dev \
        libxrandr-dev libxinerama-dev libxss-dev \
        libinput-dev libudev-dev libsystemd-dev \
        xvfb xauth git gcc clang libclang-rt-19-dev make pkg-config \
        fonts-dejavu-core
elif command -v dnf >/dev/null 2>&1; then
    dnf install -y --setopt=install_weak_deps=False \
        wayland-devel \
        mesa-libEGL-devel mesa-libGL-devel \
        libX11-devel libXext-devel libXcursor-devel libXft-devel \
        libXrandr-devel libXinerama-devel libXScrnSaver-devel \
        libinput-devel systemd-devel \
        libasan libubsan \
        xorg-x11-server-Xvfb dejavu-sans-fonts \
        git gcc clang make pkgconf-pkg-config findutils diffutils
elif command -v pacman >/dev/null 2>&1; then
    pacman -Syu --noconfirm --needed \
        wayland \
        libx11 libxext libxcursor libxft libxrandr libxinerama libxss \
        libinput systemd \
        xorg-server-xvfb ttf-dejavu \
        git gcc clang make pkgconf
else
    echo "unknown distribution: no apt-get/dnf/pacman" >&2
    exit 1
fi

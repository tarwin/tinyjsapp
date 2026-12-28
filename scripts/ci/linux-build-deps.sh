#!/bin/sh
# The apt packages a Linux release build needs, in an ubuntu:22.04 container.
# release.yml and checks.yml both run this, so a PR builds against exactly
# what a release does.
set -e
# The container runs as root and has no sudo; a runner or a desktop does.
root() { if [ "$(id -u)" = 0 ]; then "$@"; else sudo "$@"; fi; }
export DEBIAN_FRONTEND=noninteractive   # tzdata asks for a time zone otherwise
root apt-get update
# libx11-dev/libxtst-dev are listed explicitly even though they arrive
# transitively today: setup.sh treats them as OPTIONAL and drops -DTINYJS_X11
# (global hotkeys) with no build error if they're absent, so leaving them to
# chance means a runner image can quietly ship a release with the feature
# missing.
# libpipewire-0.3-dev: Wayland mouseTracking is compiled INTO the launcher (it
# consumes the ScreenCast portal's stream in-process), so unlike the EQ — which
# spawns pw-cli tools and can prompt the user to install them at runtime — a
# launcher built without this ships with the feature permanently absent. Every
# release before this line did.
# g++-12: txiki's bundled ada URL parser uses constexpr std::string (C++20,
# GCC 12+); jammy's default GCC 11 fails hard on it. Using jammy's own gcc-12
# does NOT raise the floor: 22.04's libstdc++6 runtime is built from GCC 12 and
# ships GLIBCXX_3.4.30 — the exact ceiling verify-linux-binaries.sh asserts.
# libffi-dev: tjs links system libffi. GitHub's runner image happens to
# preinstall it; the container doesn't.
# git to python3: also in the runner image, not in the container. setup.sh
# clones and downloads, the headless checks need python3.
root apt-get install -y git curl ca-certificates unzip python3 build-essential g++-12 cmake ninja-build pkg-config \
  libgtk-3-dev libwebkit2gtk-4.1-dev libayatana-appindicator3-dev \
  libwebkit2gtk-4.1-0 libx11-dev libxtst-dev libpipewire-0.3-dev \
  libffi-dev xvfb

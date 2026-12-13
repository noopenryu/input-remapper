# syntax=docker/dockerfile:1
# Test/build image for input-remapper.
#
# Isolation contract (see docs/development.md):
#   * Dependencies are baked into the image at build time (apt layer).
#     Running the tests needs no network: compose uses `network_mode: none`.
#   * Nothing in this image talks to the host's input-remapperd, systemd,
#     /dev/input, /dev/uinput, or /run/input-remapper/*.sock.
#     Those are simply not mounted (see compose.yaml) and no device or
#     privileged mode is requested anywhere.
#   * The image runs as an unprivileged builder user, never as root at
#     test/build time.

FROM ubuntu:26.04@sha256:a8417def3fc37c2d8cf513fe69ef871d415a45a27847779fae461c5047710edd AS base

ENV DEBIAN_FRONTEND=noninteractive

# Same dependency set as README "Dependencies (Ubuntu 26.04+)", plus
# dpkg-dev for `dpkg-deb --info/--contents` verification in-container.
# libcatch2-dev is the resolute package providing Catch2 3 + CMake config.
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        ninja-build \
        pkg-config \
        libevdev-dev \
        libudev-dev \
        libyaml-cpp-dev \
        libftxui-dev \
        libsystemd-dev \
        libcatch2-dev \
        dpkg-dev \
        file \
 && rm -rf /var/lib/apt/lists/*

# Unprivileged builder. UID/GID are overridable so compose can map the
# host user's IDs (files written into the named build volume / exported
# .deb then belong to that user, never to host root).
ARG BUILDER_UID=1000
ARG BUILDER_GID=1000
# ubuntu:* images ship a user with uid/gid 1000. Remove it (image-local
# only) so `builder` can own exactly BUILDER_UID:BUILDER_GID — that is
# what compose maps the host user to, and what the build volume is
# populated with. Creation below still tolerates ids being taken.
RUN userdel -r ubuntu 2>/dev/null || true; groupdel ubuntu 2>/dev/null || true; \
    if ! getent group builder >/dev/null; then \
        groupadd --gid "${BUILDER_GID}" builder 2>/dev/null || groupadd builder; \
    fi \
 && if ! id builder >/dev/null 2>&1; then \
        useradd --uid "${BUILDER_UID}" --gid builder \
            --home-dir /tmp/builder-home --create-home --shell /bin/bash builder \
        2>/dev/null \
        || useradd --gid builder \
            --home-dir /tmp/builder-home --create-home --shell /bin/bash builder; \
    fi \
 && mkdir -p /tmp/builder-home && chown builder:builder /tmp/builder-home

WORKDIR /src

# .dockerignore keeps host build/, dist/ and .git/ out of the context,
# so a host CMakeCache (which embeds host paths) can never leak in.
COPY . /src

# /build is the build area (mounted as a named volume in compose), kept outside
# /src so bind-mounting ./:/src:ro works even when no host build/ exists.
# /out is only an optional, explicit .deb export point when a caller
# bind-mounts a host directory there (scripts/docker.sh deb).
RUN chmod +x /src/docker/entrypoint.sh /src/scripts/build-deb.sh \
 && mkdir -p /build /out \
 && chown -R builder:builder /src /build /out

USER builder
ENV HOME=/tmp/builder-home
ENV INPUT_REMAPPER_BUILD_DIR=/build

ENTRYPOINT ["/src/docker/entrypoint.sh"]
CMD ["test", "release"]

#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IMAGE="${IMAGE:-ubuntu:22.04}"

exec podman run --rm -it \
  -v "$SCRIPT_DIR":/src:Z \
  -w /src \
  "$IMAGE" \
  bash -lc '
    set -euo pipefail
    export DEBIAN_FRONTEND=noninteractive

    apt-get update
    apt-get install -y --no-install-recommends \
      ca-certificates curl git \
      build-essential autoconf automake autopoint gettext libtool pkg-config \
      libglib2.0-dev libncurses-dev libslang2-dev \
      imagemagick ffmpeg poppler-utils jp2a chafa

    # Build and install msee
    ./autogen.sh
    ./configure --prefix=/usr/local
    make -j"$(nproc)"
    make install

    # Download test media for preview testing (into current folder /src)
    curl -fsSL -o /src/test-image.jpg "https://picsum.photos/640/360.jpg"
    curl -fsSL -o /src/test-video.mp4 "https://interactive-examples.mdn.mozilla.net/media/cc0-videos/flower.mp4"
    echo "Downloaded test media to /src (test-image.jpg, test-video.mp4)"

    # Install opencode
    curl -fsSL https://opencode.ai/v2/install | bash
    export PATH="$HOME/.opencode/bin:$PATH"
    grep -q ".opencode/bin" /root/.bashrc 2>/dev/null || echo "export PATH=\"\$HOME/.opencode/bin:\$PATH\"" >> /root/.bashrc

    echo
    echo "msee built and installed. opencode installed."
    echo "Test media: /src (test-image.jpg, test-video.mp4)"
    exec bash
  '

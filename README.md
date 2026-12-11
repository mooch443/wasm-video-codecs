# Wasm video codecs

This repository builds the shared codec dependency for the Standard and Python
editions of [TRex in the browser](https://github.com/mooch443/trex/tree/webui/Application/web).

Each release includes a relocatable `wasm-video-codecs-emscripten-7.0.4.tar.gz`
archive with FFmpeg 7.1.2, x264, static Wasm libraries, headers, and `pkg-config`
files. Both libraries use Emscripten 7.0.4 and are compiled with `-pthread` and
`-fPIC`. Consumers link the archives into their own WebAssembly application.
Verify the archive against the published `SHA256SUMS` and extract it into a
directory on the consumer's CMake find root path.

The matching `-source.tar.gz` archive contains the exact FFmpeg and x264 source
with the upstream license texts and the build recipe. The recipe is derived
from TRex and licensed under the GNU AGPL v3 or later.

To reproduce a release locally, activate Emscripten 7.0.4 and run
`./build-codecs.sh` with Git, Make, `pkg-config`, `tar`, and `shasum` installed.
The script writes both archives and their SHA-256 checksums in `dist/`. Pushing
a `v*` tag builds and publishes the same files through GitHub Actions.

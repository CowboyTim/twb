# TWB

TWB (working name: *Tim's WebBrowser*) is a web browser with its own HTML, CSS
and JavaScript engines and its own Vulkan renderer.

**Status:** early. There is a window that shows a built-in test page, drawn by a
sandboxed process, and a separate network transport. It cannot load web pages yet.
[docs/PLAN.md](docs/PLAN.md) has the design and the milestones.

## Goals

- Tabs, incognito windows, bookmarks and settings
- HTTP/1.1, HTTP/2 and HTTP/3 (QUIC), through libcurl for now
- HTML, CSS and JavaScript engines written from scratch
- Own 2D drawing on Vulkan; libraries for fonts, images and video
- Every tab in its own sandboxed process
- XSS defences, cookies, localStorage and an HTTP cache

## Building

Linux x86-64 only. On Ubuntu 24.04:

```sh
sudo apt install build-essential clang cmake ninja-build libclang-rt-18-dev \
  python3-venv glslc libvulkan-dev vulkan-validationlayers mesa-vulkan-drivers \
  libx11-dev libxext-dev libxcursor-dev libxi-dev libxrandr-dev libxss-dev \
  libxfixes-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols \
  libegl-dev fonts-dejavu-core xvfb xdotool x11-apps
scripts/deps.sh                 # once: builds curl, OpenSSL and others in .deps/
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Other presets are `release`, `clang`, `asan` (sanitizers) and `fuzz`
(libFuzzer). `scripts/check.sh` builds and tests everything CI does.

To start the browser:

```sh
build/debug/twb
```

It needs Vulkan 1.3 and Landlock (Linux 5.13 or later). It refuses to start if
the system denies unprivileged user namespaces, as Ubuntu 24.04 does by default;
`--allow-partial-sandbox` then runs it with the remaining layers. `--headless`
runs without a window and takes commands on standard input; see `--help`.

To fetch a page over a given HTTP version:

```sh
build/debug/twb-fetch -i --http3 https://cloudflare-quic.com/
```

Set `TWB_LOG=debug` for more log output, `TWB_FONT` to use another font file, and
`TWB_VULKAN_VALIDATION=1` to stop at any Vulkan validation error.

## License

[MIT](LICENSE)

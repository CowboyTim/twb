# TWB

TWB (working name: *Tim's WebBrowser*) is a web browser with its own HTML, CSS
and JavaScript engines and its own Vulkan renderer.

**Status:** early. The network transport works; there is no browser window yet.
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
sudo apt install build-essential clang cmake ninja-build libclang-rt-18-dev python3-venv
scripts/deps.sh                 # once: builds curl, OpenSSL and others in .deps/
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Other presets are `release`, `clang`, `asan` (sanitizers) and `fuzz`
(libFuzzer). `scripts/check.sh` builds and tests everything CI does.

To fetch a page over a given HTTP version:

```sh
build/debug/twb-fetch -i --http3 https://cloudflare-quic.com/
```

Set `TWB_LOG=debug` for more log output.

## License

[MIT](LICENSE)

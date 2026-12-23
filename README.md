# TWB

TWB (working name: *Tim's WebBrowser*) is a web browser with its own HTML, CSS
and JavaScript engines and its own Vulkan renderer.

**Status:** planning. There is no code to build yet. See
[docs/PLAN.md](docs/PLAN.md).

## Goals

- Tabs, incognito windows, bookmarks and settings
- HTTP/1.1, HTTP/2 and HTTP/3 (QUIC), through libcurl for now
- HTML, CSS and JavaScript engines written from scratch
- Own 2D drawing on Vulkan; libraries for fonts, images and video
- Every tab in its own sandboxed process
- XSS defences, cookies, localStorage and an HTTP cache

## License

[MIT](LICENSE)

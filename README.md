# TWB

TWB (working name: *Tim's WebBrowser*) is a web browser with its own HTML, CSS
and JavaScript engines and its own Vulkan renderer.

**Status:** early. It shows the text, images and basic CSS of web pages, in tabs and
incognito windows, with history, bookmarks, cookies and a cache. Forms work.
JavaScript in pages works too, and sites are protected from each other and from scripts
that someone smuggles in, as their policies demand. Flexbox, grid, tables, web fonts, animations,
canvas, SVG and animated images work, and many news and reference sites look as they should.
So do shadow DOM, custom elements, editing in pages, workers, service workers, WebSocket, downloads and uploads.
Video, sound and IndexedDB are still missing, among others.
[docs/PLAN.md](docs/PLAN.md) has the design and the milestones.

## Goals

To replace Firefox for everyday use, and to handle any web page. On the way there:

- Tabs, incognito windows, bookmarks and settings
- HTTP/1.1, HTTP/2 and HTTP/3 (QUIC), through libcurl for now
- HTML, CSS and JavaScript engines written from scratch
- Own 2D drawing on Vulkan; libraries for fonts, images and video
- Every tab in its own sandboxed process
- XSS defences, cookies, localStorage and an HTTP cache

## Building

Linux on x86-64 and ARM64, such as a Raspberry Pi 4 or 5 with a 64-bit system. On Ubuntu 24.04:

```sh
sudo apt install build-essential clang cmake ninja-build libclang-rt-18-dev \
  python3-venv nasm gperf glslc libvulkan-dev vulkan-validationlayers mesa-vulkan-drivers \
  libx11-dev libxext-dev libxcursor-dev libxi-dev libxrandr-dev libxss-dev \
  libxfixes-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols \
  libegl-dev fonts-dejavu-core xvfb xdotool x11-apps labwc grim wtype
scripts/deps.sh                 # once: builds curl, OpenSSL and others in .deps/, and gets test data
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Other presets are `release` (use this one to browse), `clang`, `asan` (sanitizers), `tsan` (which finds
what threads do to each other; for the tests of pages, workers and the network) and `fuzz` (libFuzzer). `scripts/check.sh` builds and tests everything CI does. On Debian 13 and
Raspberry Pi OS 13 (older ones have a CMake that is too old), take `libclang-rt-dev`, without the
version. With less than 8 GB of memory, build with
fewer jobs: `cmake --build --preset release -j 2`.

`scripts/measure.py` measures the start, memory, scrolling and disk writes of the release build;
[docs/MEASUREMENTS.md](docs/MEASUREMENTS.md) has the results.

To start the browser:

```sh
build/debug/twb example.com
```

It needs Vulkan 1.3, and a system that allows unprivileged user namespaces for its
sandbox; Landlock is used too if the kernel has it. Ubuntu 24.04 denies the namespaces by
default. TWB then refuses to start, unless `--allow-partial-sandbox` tells it to make do with
Landlock and the other layers. It uses Wayland if the server draws title bars, and
otherwise X11; `SDL_VIDEO_DRIVER=wayland` or `x11` overrides that. `--headless`
runs without a window and takes commands on standard input; see `--help`. TWB can
only open its profile, its cache and the fonts, and with `--headless` also the current and the
temporary directory, for screenshots.

The scripts of web pages run, unless the settings page or `--no-javascript` says
otherwise. Frames work if they are of the same site as the page; others need processes of
their own (milestone M9). Text of a page can be selected with the mouse or the keyboard and copied
with Ctrl+C. What a page makes editable can be edited, with Ctrl+B, Ctrl+I, Ctrl+U and Ctrl+Z as usual.
Workers run on threads of their own. Shared workers have a process of their own. Service workers can answer
the requests of their pages, also when there is no network. Pages and workers can keep responses in `caches`. There is no IndexedDB, among others.

The profile is in `~/.local/share/twb` and the cache in `~/.cache/twb`, or where the
XDG variables say. `--profile DIR` keeps both in another directory, and `--incognito`
starts with an incognito window. Third-party cookies are blocked; the settings page
can allow them. The address bar takes addresses, and suggests pages from the history
and bookmarks on this computer. The settings page can turn that off, and have other words
sent to a search engine.

Downloads go to the desktop's folder for them, or where `--downloads DIR` says; Ctrl+J lists them.
Files for a page are chosen in the desktop's own file chooser, or in a simple one if it has none.
A page only ever gets the files that were chosen, not their folder. They cannot be dropped on a page yet.

| Keys | |
|---|---|
| Ctrl+T, Ctrl+W, Ctrl+Shift+T | open, close and reopen a tab |
| Ctrl+Tab, Ctrl+PageUp/PageDown, Ctrl+1 to 9 | switch tabs |
| Ctrl+N, Ctrl+Shift+N | new window, new incognito window |
| Ctrl+L, Alt+D, F6 | go to the address bar; Alt+Enter there opens a new tab |
| Alt+Left, Alt+Right, Alt+Home | back, forward, new tab page |
| F5 or Ctrl+R, with Ctrl or Shift | reload, without the cache |
| Escape | stop loading |
| Ctrl+D, Ctrl+Shift+O, Ctrl+H | bookmark this page, bookmarks, history |
| Ctrl+J | downloads |
| Ctrl+Shift+B | show or hide the bookmarks bar |
| Ctrl+Q | quit |

Ctrl+click or a middle click opens a link in a background tab.

To fetch a page over a given HTTP version:

```sh
build/debug/twb-fetch -i --http3 https://cloudflare-quic.com/
```

To run JavaScript from a file, from the command line, or line by line without arguments:

```sh
build/release/src/js/twb-js -e '[1, 2, 3].map(x => x ** 2)'
```

Set `TWB_LOG=debug` for more log output, and
`TWB_VULKAN_VALIDATION=1` to stop at any Vulkan validation error.

## License

[MIT](LICENSE). `src/url/public_suffixes.inc` is generated from the
[Public Suffix List](https://publicsuffix.org/) and is under the MPL 2.0.

# TWB plan

**The goal:** TWB replaces Firefox for everyday use, and handles any web page, including
those that are really applications: WebGL and WebGPU, WebAssembly, Web Serial and so
on. What is missing on the way there is a matter of order, not of scope.

What it does differently, and has to keep:

- **Quiet on the disk.** Nothing is written while nothing happens, and a visited page
  costs a few small appends, not a database transaction. Tests measure this.
- **Only a browser.** No accounts, cloud, sync, AI, recommended content or telemetry. It
  contacts only what the user opens, or what a page or extension asks for.
- **The clipboard belongs to the user.** Selecting the address, which a click does,
  copies nothing, also not to the X11 selection for the middle mouse button.
- **Fast on small computers.** The Raspberry Pi 5 is the reference: what is fast there
  is fast everywhere.

What TWB is to become, and how. [Milestones](#8-milestones) says how far it is.

## 1. Scope

| Area | From scratch | From a library |
|---|---|---|
| HTML, DOM, CSS, layout | all of it | |
| JavaScript | parser, bytecode VM, GC, builtins | |
| Drawing | display lists, rasteriser, compositor on Vulkan | Vulkan loader |
| Text | line layout, glyph atlas | FreeType, HarfBuzz, fontconfig; ICU for bidi and line breaking |
| Network | fetch logic, cookies, HTTP cache, CORS, CSP | libcurl |
| Images | animation scheduling, SVG | libpng, libjpeg-turbo, giflib, libwebp, libavif with dav1d |
| Audio and video | media element, A/V sync | FFmpeg |
| Window, input, clipboard, IME, audio out | | SDL3 |
| Storage | file formats, quotas, partitioning | |

First target: Linux x86-64, then Linux on ARM (M6c). Platform code stays behind an
interface so that other systems remain possible. Both are supported equally, and
CI builds and tests each:

| | Example | Drawing | JavaScript |
|---|---|---|---|
| x86-64 | PCs | Vulkan 1.3 | JIT (M11) |
| ARM64 | Raspberry Pi 4 and 5 | Vulkan 1.3 | JIT (M11) |

Left out: 32-bit systems such as the first Pi Zero, which are too slow for the web of today,
and for now computers without Vulkan 1.3, such as the Pi 3 and Zero 2. Those would need a
painter that works on the processor.

Later, but part of the goal (M11 to M15): a JavaScript JIT, WebAssembly, WebGL, WebGPU,
WebRTC, Web Serial and other devices, Firefox extensions, devtools, printing, and DRM for
sites such as Spotify. Left out: a password store, for which there are extensions, and sync.

## 2. Process architecture

```
                 +---------------------------+
                 | browser (trusted)         |
                 | windows, tabs, bookmarks, |
                 | settings, permissions     |
                 +--+--------+--------+------+
                    |        |        |
         +----------+   +----+----+   +-----------+
         | network  |   | gpu     |   | renderer  |  one or more per tab
         | curl,    |   | Vulkan, |   | HTML, CSS,|
         | cookies, |   | raster, |   | JS, layout|
         | cache    |   | present |   +-----+-----+
         +----------+   +---------+         |
                                      +-----+-----+
                                      | decoder   |  images, audio, video
                                      +-----------+
```

- **Browser** owns all policy and the profile data, including localStorage. It
  never parses web content.
- **Network** is the only process with internet access. It owns the cookie and
  HTTP cache files.
- **GPU** is the only process with a Vulkan device, and therefore owns the
  window: a Wayland surface cannot be presented to from another process. It
  passes input on to the browser. Renderers send it display lists directly,
  which it validates as untrusted input. Each window has a GPU process of its
  own, so that a crash affects only that window, and incognito windows share
  none with normal ones. After a crash a new one takes over, and the pages stay
  as they are; a window whose GPU process keeps crashing is closed.
- **Renderer** has no file, network or GPU access. Tabs never share a renderer.
  It parses and rasterises fonts itself, since web fonts are untrusted, and
  sends only glyph bitmaps.
- **Decoder** contains the third-party media codecs, the likeliest source of
  memory-safety bugs. One per renderer.

**One process per tab is not enough.** Navigating a tab to another site, or
embedding a cross-site iframe, would otherwise put two sites in one address
space. The rule is therefore one process per *(tab, site)*:

1. A cross-site navigation always starts a new renderer.
2. Cross-site iframes get their own renderer (M9). Until that lands, they are
   **not loaded**, rather than loaded into the parent's process. The network
   process refuses them, so that not even a compromised renderer gets one.

Frames of the same site share the renderer, but not the JavaScript engine: each
origin has one of its own, and so has every document that a sandbox or a `data:`
URL gives an opaque origin. A script cannot hold an object of another origin, only
a stand-in for its window. The network process knows every document of a tab, with
its address, policy and origin, and answers each as what it is. The history does
not know about frames yet; that comes with their processes.

`window.opener` and `postMessage` between tabs go through the browser process.

**IPC:** Unix `SOCK_SEQPACKET` socketpairs, with memfd shared memory for bulk
data. Messages are plain structs that list their fields once; templates derive
bounds-checked encoding and decoding from that (`src/ipc/serialize.h`). Shared
memory is sealed before it is sent, so it cannot change while it is being
validated. The browser binds each channel to its process's site and derives
the origin from that, never from what a renderer claims.

**Sandbox (Linux):** `no_new_privs` and Landlock everywhere, and seccomp-bpf in all
but the browser process. That one gives up the user's files too, except for the
profile, the cache and the fonts, before it starts the others. It needs what they
need, as nobody gets more rights than the process that started it. Only the files process
is started before that, see below. The renderer also gets its own user, PID, network, IPC and UTS namespaces, a short
list of allowed system calls, and no executable memory. The GPU process keeps
access to drivers and the display server, so its filter lists what is forbidden
instead: user files, other processes in `/proc`, the network, and starting programs.
Once it has reached the display server, and before it gets anything from a page, it
gives up making connections, as D-Bus would let it start programs outside the
sandbox. Whatever else the sandboxed processes need from the user's session, such as
the file chooser, camera and microphone, the browser process will hand to them as
open descriptors. X11 lets every client read the keyboard and act on other windows;
only Wayland closes that. M6b looks into it. Some distributions,
including Ubuntu 24.04, restrict unprivileged user namespaces, so an AppArmor
profile is needed there. If a required layer is unavailable, TWB refuses to
start unless `--no-sandbox` is given, or `--allow-partial-sandbox` when only
namespaces are missing.

**Files of the user.** Downloads and uploads go through a process of their own, `twb-files`, which
never sees anything that a page says except names and the types that it asks for. It can read
what the user can, write only to the folder for downloads, and has no network. Pages get open files
and never a path.

- *Downloads:* the network process gets an open file and writes what arrives to it. Until all is there
  the name ends in `.part`. Names from a site lose everything that is a path, hidden or misleading, and
  nothing gets overwritten. A page may start one download without a click, not a series.
- *Uploads:* the user chooses in the file chooser of the desktop (the XDG portal, over D-Bus), or
  in a simple one of our own if there is none. The page gets those files open for reading, and
  only after a click or key. They are sent from disk as they are read, whatever their size. A file that
  changed after it was chosen can no longer be read.

Our own chooser trusts that clicks and keys come from the user, and those arrive through the GPU
process. If a page took over that process, it could choose files by itself. The portal does not have
this problem. For the same reason, files cannot be dropped on a page yet: which
files those are would come from the GPU process too.

Also lacking: resuming downloads, a warning about running ones when the last window closes, and
choosing whole folders (`webkitdirectory`). Without Landlock the files process can
write wherever the user can.

**Namespaces and Landlock (M5b).** Two ways to limit files, from one list of paths for
each process:

- *A view of its own:* a mount namespace in which only those paths exist.
- *Landlock:* rules on top of the file system as it is.

At the start TWB finds out what the system has, and uses all that works. The browser
process first takes a view with what it and its children need. With Landlock, each
process then limits itself further; it also forbids mounting, so the children keep the
browser's view. Without Landlock, as on Raspberry Pi OS, each child makes a smaller view
of its own instead. Every child also gets a PID namespace, and all but the network process
have no network. TWB refuses to start if neither way works.

The Pi 5 has pages of 16 KiB, so nothing may assume 4. User, PID and mount namespaces
and seccomp work there without root (checked on 6.18).

**Wayland and X11 (M5b).** Both have to work. If a Wayland server answers, TWB uses that,
and the GPU process does not even get to see X11. Otherwise it uses X11, and also if
the server leaves title bars to the program, as GNOME's does. For those TWB should draw
its own (M7), so that they can use Wayland too. The variable `SDL_VIDEO_DRIVER`
overrides this.

**To investigate (M6b): a window process.** The GPU process handles what tabs send
and also has the display connection. A small process of its own could have that
instead, with the window, input and clipboard, and get only finished images. Tabs
never get a window or connection of their own, as X11 has no rights per window. To
find out:

- Frames must stay on the graphics card: only a handle to the image (dma-buf) goes to
  the window process, through DRI3 and Present on X11 and linux-dmabuf on Wayland.
  Copying through shared memory is no option: at 4K and 60 Hz each copy is 2 GB/s.
- Which drivers can do it, NVIDIA's above all, and how do both sides know when an
  image is ready?
- Frame times and input delay before and after, on real graphics cards.
- Whether SDL can still be used for the window without Vulkan in the same process.

Where this is not possible or measurably slower, the GPU process keeps the display
connection as today, and Wayland is the advice.

## 3. Engines

### HTML and DOM
WHATWG tokenizer and tree builder with full error recovery, incremental
parsing, encoding detection, `document.write`, fragment parsing for
`innerHTML`, events, and shadow DOM later.

### CSS and layout
Syntax parser, selectors, cascade, custom properties (`@property` as well), computed styles and style
invalidation. Layout order: block and inline, positioning, floats, flexbox,
tables, grid. Transforms, animations and transitions follow.

### JavaScript
Lexer and parser to AST, then bytecode, run by a register-based interpreter.
Mark-sweep GC covering both JS and DOM objects, so cycles between them are
collected. Objects are traced precisely, and the native stack is searched for
anything that looks like a pointer to one, so that C++ code can hold them in
local variables. Everything is compiled at once, not when a function is first
called. Object shapes and inline caches. Then generators, async,
modules, `Proxy`, `Intl` (with the data of ICU) and an own regex engine with a step limit.
WebIDL files generate the DOM bindings.

There is no JIT before M11. It is a large attack surface, and its absence allows
forbidding executable memory in renderers until then. M11 has to say how much of that
stays.

### Rendering
Style tree -> layout tree -> display list -> GPU process -> tiles -> compositor.
Vulkan 1.3 with dynamic rendering. Primitives: rectangles, rounded rectangles,
borders, gradients, shadows, images, clips, glyphs and paths. Scrolling and
compositor animations do not wait for the renderer's main thread. The browser's
own UI uses the same drawing library with a small widget toolkit.

### Media
FFmpeg does demuxing and decoding; frames reach the GPU process through shared
memory first and Vulkan Video later. Autoplay with sound is blocked until the
user interacts. Media Source Extensions come after plain `<video>`. SDL3 plays
the sound, through whatever the system has (PipeWire, PulseAudio or ALSA).

Microphone and camera (`getUserMedia`, `MediaRecorder`) use what Linux offers:
PipeWire for sound, V4L2 or PipeWire for pictures. A process of its own opens the
devices, only on HTTPS pages, only after the user has allowed it for that site, and
the tab shows it for as long as they are in use. Calls with others need WebRTC too,
which is not in the first version.

## 4. Networking

HTTP/1.1, HTTP/2, and HTTP/3 with fallback when UDP is blocked. `Alt-Svc`
discovers HTTP/3. For a WebSocket, libcurl
makes the connection, with TLS; the handshake and the frames are TWB's own, as are all
checks of what the server sends. Messages are not compressed.

**Distribution curl cannot be assumed to have HTTP/3:** Ubuntu 24.04's 8.5.0
does not. The build pins and compiles curl, ngtcp2 (1.12+), nghttp3 and OpenSSL
(3.5+). The build fails if the resulting curl lacks `HTTP2` or `HTTP3`.

curl does transport only. TWB owns, above it and behind a `Transport` interface
so curl can be replaced later:

- **Redirects**, because each hop needs cookie, CORS, CSP and mixed-content
  checks.
- **Cookies**: `HttpOnly`, `Secure`, `SameSite` (default `Lax`), `__Host-` and
  `__Secure-` prefixes, `Partitioned`, and the Public Suffix List.
  Third-party cookies are blocked unless the user allows them in the settings;
  partitioned ones always work.
- **HTTP cache** (RFC 9111): validation, `Vary`, size-limited LRU, partitioned
  by top-level site. On disk only: the system keeps what was read lately in
  memory. Range requests come with media.
- **HSTS**, certificate error pages, and HTTPS-first navigation.

## 5. Storage and incognito

The profile lives in `$XDG_DATA_HOME/twb` and the cache in
`$XDG_CACHE_HOME/twb`.

| Data | Key | Notes |
|---|---|---|
| Cookies | partition, domain, path, name | values never sent to renderers if `HttpOnly` |
| localStorage | top-level site, origin | quota about 5 MiB per origin; `storage` events across tabs |
| sessionStorage | tab, origin | memory only |
| HTTP cache | top-level site, URL | clearable separately |
| Bookmarks | id | folders and ordering; HTML import and export later |
| History, settings | | settings have typed defaults and a schema version |

There is no database. Two small pieces in `src/storage` cover everything:

- **Atomic JSON file** for bookmarks and settings: write a temporary file,
  `fsync`, rename over the old one, `fsync` the directory. Readable and easy to
  back up.
- **Record log** for cookies, localStorage, history and the cache index: an
  append-only file of checksummed records, loaded into memory at start and
  compacted when mostly stale. A torn record at the end after a crash is
  dropped. localStorage uses one log per origin, opened on first use and deleted
  when it is cleared.

A page gets a copy of its localStorage or sessionStorage when it first asks, and
then only the changes. Its own changes apply at once in the copy; the browser
process decides on one order for all of them and tells every page of the origin,
so that all copies end up the same. A page that is too busy to listen gets a new
copy later. The quota is per origin only: a site with many
subdomains can use more.

HTTP cache bodies are separate files. History is capped by age and count, so
address bar search can run in memory. Each file has one writing process, and a
lock on the profile stops a second TWB instance from opening it. The network
process may write only to `network/` in the profile and to the cache.

IndexedDB would need ordered keys and transactions, which the record log does
not offer. Its storage gets designed when IndexedDB enters scope.

**Incognito** is a separate in-memory profile with its own network process,
cookies, cache, HSTS state and TLS sessions. All incognito windows share it and
it is discarded when the last one closes. Nothing is written to disk except
downloads and bookmarks the user explicitly saves. The new-tab page says that
incognito does not hide traffic from the network or from sites.

## 6. Web security

A browser cannot stop a site from having an XSS bug. It can enforce the
policies that prevent or contain one. Heuristic XSS filters are deliberately
excluded: other browsers removed theirs because they were bypassable and
introduced leaks of their own.

- **Same-origin policy** in DOM, storage and fetch, plus CORS with preflight
- **Content Security Policy** level 3: nonces, hashes, `strict-dynamic`,
  `frame-ancestors`, reporting. The renderer checks what it loads and runs, and
  the network process where redirects lead. Reports go to `report-uri`, but not
  to `report-to` yet
- **Trusted Types**, and a built-in HTML sanitizer behind `setHTML()`. That one
  parses in a document where nothing loads or runs, and moves over what is left
- `HttpOnly` cookies that never enter a renderer
- `<script>` inserted through `innerHTML` does not run; `javascript:` URLs are
  subject to CSP and blocked when pasted into the address bar
- `X-Content-Type-Options`, script MIME checks, `X-Frame-Options`, iframe
  `sandbox`, Referrer-Policy, Subresource Integrity, mixed-content blocking
- Cross-origin responses that a page may not read are withheld from its renderer
  (ORB), so that a compromised renderer cannot read them either
- The address bar suggests pages from the history and bookmarks only, and sends
  nothing that is typed to a search engine unless the user picks one in the
  settings
- Internal `twb:` pages (new tab, history, bookmarks, settings) are HTML from the
  browser process, shown by a renderer of their own that has no network. What
  they can do are links to `twb:do`, which the browser accepts from these pages
  only. Web content cannot navigate to them, and typed `twb:` addresses lose
  their parameters

## 7. Code and tooling

C++20, CMake and Ninja, GCC and Clang. No exceptions or RTTI in engine code.

```
src/base      strings, containers, event loop, logging
src/ipc       messages, channels, shared memory
src/sandbox   process launch and confinement
src/storage   JSON, atomic files, record log
src/url       URLs, sites and the Public Suffix List
src/csp       Content Security Policy and Subresource Integrity
src/net       transport
src/network   the network process: fetch policy, cookies, cache, downloads
src/files     the files process: folders, the desktop's file chooser
src/html      tokenizer, tree construction, encodings
src/dom
src/css       parser, cascade, computed styles
src/layout    boxes, lines, painting, hit testing
src/js        parser, VM, GC, builtins
src/bindings  the DOM and other web interfaces for scripts, generated from WebIDL
src/gfx       display lists, text
src/gpu       compositor, Vulkan painter, window
src/renderer  the renderer process: loading, stylesheets, images, scripts, input, forms
src/decoder   the decoder process
src/browser   windows, tabs, internal pages, bookmarks, history, settings, profiles
tests/  fuzz/  third_party/
```

**Workers** are threads of the renderer process, each with an engine, a heap and an event loop of its
own (`src/renderer/worker_thread.cc`). Nothing that scripts can see is shared between threads: messages are
copied, and what is handed over leaves its old place. Only the thread of the page talks to other
processes, so a worker asks that one for what it loads. The network process knows each worker as a
document, with the address and the policies that its script came with. A worker that does not stop
is ended from outside, as the engine looks for that in every loop; a page that goes waits for its workers.
Threads give no protection from each other, which does not matter here: a worker is always of the same site as its page.

**Shared and service workers** belong to several tabs, and tabs never share a process. So each gets
a process of its own, a *worker host*: the renderer program with an empty page that is never shown, whose
address is that of the script. The worker runs there on a thread as others do, and the empty page loads for
it. Hosts belong to a session, so incognito has its own, and there is one for each origin, address and name.

- The browser process starts and ends hosts, and derives the site from the page that asks, never from what
  it says: the script has to be of the same site, and the host gets the origin of the script. A shared worker ends when no page is connected any more; a service worker when it has
  had nothing to do for 30 seconds, or when an event takes longer than five minutes.
- A `MessagePort` to another process has a number on each side. The browser process knows which two belong
  together, passes the messages on without reading them, and closes the other end when a process goes. A port
  that is sent along gets new numbers. There are limits to the ports of a page and to what may wait.
- Registrations of service workers, and their scripts, are kept in the profile: a record log per origin,
  as localStorage has, and files for the bodies as in the HTTP cache.
- The Cache API (`caches`) is kept in the same way, in `caches` in the profile. The browser process has the caches of
  each origin and decides what matches; the page or worker gets the results in small batches. Looking writes nothing,
  not even a time of last use; a put writes its bodies and one record. An origin may have 1 GiB, or 256 MiB in incognito,
  where all of it stays in memory until the session ends. Missing: a limit for all origins together, and removing what
  was not used for long.
- A request of a page with a service worker goes to the browser process, which passes it to the host as a `fetch` event.
  If the worker leaves it alone, the page's process sends it to the network process as usual. An answer of the worker
  goes to the network process as well, with the request: that one checks it as it checks what a server sends (redirects,
  frames, policies, types), so a page's process never gets more through a worker than it would without. Bodies come in
  pieces, at most a few at a time. Pages without a service worker do not take this way at all.
- For a navigation the browser process asks the worker before the network process, and waits 30 seconds at most: a broken
  worker must not make a site unreachable. Shift and reload goes past the worker.
- What a worker fetches from another site without its permission stays hidden from its scripts, but can be given to the
  page or put into a cache as it is.
- A document that may have service workers tells the browser process its address before any of its scripts run, and
  waits for the answer, which names the worker that controls it: at most two seconds, and normally too short to measure.
- Messages and ports to a service worker that still starts wait in the browser process and go on in order.
- Nothing is written to the profile for pages without service workers, nor when a page with one is merely visited again.
- Missing in service workers: the current address of a page after `pushState()` or a fragment, the order of clients by
  focus, workers as clients (a dedicated worker counts as its page, a shared one is not controlled), `openWindow()` and
  `navigate()`, the header `Clear-Site-Data`, `blob:` addresses made by a page, and refusing a script that throws when it is
  registered. Missing in `fetch` events: a redirect is followed without asking a worker again; `about:srcdoc` and `blob:` frames do not
  inherit the worker of their page; a worker that passes on a download faster than it can be saved is stopped at 512 MiB
  waiting; navigation preload and static routing. A `keepalive` request that still waits in the network process is lost
  when its page goes.
- `SharedWorker` scripts from `blob:` and `data:` addresses exist in one process only, so their text goes along with
  the request, and the policies of the page with it. A `data:` one has an origin that nobody else has: no cookies,
  no storage. Missing: `extendedLifetime`.
- A stream can be transferred between a page and its own workers only. A shared or service worker is in another process,
  and sending one there throws a `DataCloneError`.
- An incognito session ends with its last window. Pages that are still being left keep it for a moment, but a new
  window never gets it.

**Questions and leaving a page.** `alert()`, `confirm()` and `prompt()` stop the page until the user answers.
The browser process draws the question inside the tab, under the host that asks, and the rest of the
browser stays usable: other tabs work, and the tab can be closed. From the second question on, the user
can block all others of that page. A question in a background tab waits until its tab is shown.
Before a page is left, by a link, an address, closing or quitting, it gets `beforeunload`. Only a page that the
user has used can have the user asked, always in the browser's own words. A page has one second to say
whether it minds, not counting the time that the user takes, and half a second for `pagehide` and `unload`;
after that it is left anyway, so no page can hold on to its tab.

**What scripts cannot use yet** (each is simply not there, so that pages can
tell): IndexedDB and synchronous `XMLHttpRequest` in pages. Workers can draw text only with fonts that they have loaded. `Intl.DurationFormat`
takes objects, but no texts such as "PT1H" yet. `window.open()` opens a tab after the user has clicked, but
the page gets no handle to it. A stream that is uploaded is read to its end first, and
`CompressionStream` does not know Brotli. `unhandledrejection` still tells the reason of
a rejection in a script of another site. A `Range` cannot be in an attribute, and moving
a selection to the left or right goes by the order of the text, also in Arabic and Hebrew.
Writing to the clipboard works only within five seconds of a click or a key, and `navigator.clipboard` carries
text only. Reading it needs a click on "Paste" in a question of the browser, each time. Pasting into an
editor brings plain text, as the browser does not ask for other kinds yet.

**The sites of M7**, in a window of 1100 × 900. What is still wrong with them needs M7b:

| Site | |
|---|---|
| Wikipedia, Arch Wiki, Hacker News, LWN, Debian, Python's documentation, belgium.be, DuckDuckGo (HTML) | right |
| BBC, VRT NWS | right, with their cookie dialogs |
| MDN, GitHub, raspberrypi.com | right; they use custom elements, import maps, `Intl` and `MessageChannel` |
| Tweakers | right, with its consent dialog |
| Stack Overflow | does not get past a check for robots |

Dependencies are pinned by version and hash in `third_party/`. Memory safety
comes from bounds-checked containers in all builds, GC handles, sanitizer runs
in CI, and a fuzz target required with every parser and IPC interface.

**Testing**

- html5lib-tests for the parser, test262 for JavaScript, Web Platform Tests for
  the rest. Pass lists are checked in, and a regression fails the build.
- test262 runs without the tests for proposals that are not in the standard,
  shared memory (`Atomics`, `SharedArrayBuffer`), tail calls, `Temporal` and
  `using` declarations (both not done yet), `Intl.DurationFormat`, and without its
  `staging` part. At least 95 % of the rest has to pass, and
  `tests/js/test262_expected.txt` lists every test that does not. Builds with
  sanitizers run only a sample.
- `tests/wpt/run.py` runs the Web Platform Tests for the DOM, forms, storage,
  history, URLs, frames, CORS, the policies and some more in the whole browser, with the server
  that these tests bring along. `tests/wpt/expected.txt` lists
  what fails; tests that pass although they are in there fail the build, too, so the
  list stays true. Pages that wait for something that never comes, such as a
  second window, are not run. Tests that can run in a worker do so, too.
- `tests/xss/vectors.txt` lists attacks that work on a page without protection, and
  some that only worked elsewhere. `xss_test.py` tries each of them in the real browser against
  every way to keep them out: nonces, hashes, `strict-dynamic`, `sandbox`, `setHTML()`
  and Trusted Types. None may get through.
- Reference-image tests on Mesa's software Vulkan driver, needing no GPU.
- A local server offering HTTP/1.1, 2 and 3 with broken and slow responses.
- Sandbox tests that try forbidden operations from inside each process type.

## 8. Milestones

M0 to M7 are done, except for M6b, which is still to be investigated, and M6c: TWB builds for ARM64 and
is tested in an emulator, but the measurements on a Raspberry Pi 5 are on hold. M7b is under way:

- Done: shadow DOM, custom elements, import maps, `Range`, selection and editing, streams,
  `MessageChannel`, WebSocket, workers on threads of their own, downloads and uploads,
  `alert()`, `confirm()` and `prompt()`, the events for leaving a page, `navigator.clipboard`, fonts in workers, the
  service workers with their `fetch` events, and the Cache API.
- On hold: IndexedDB, in a file format of its own and without SQLite.
- Left: trying the web apps on the list of sites, which is what decides that M7b is done.

The next one is M8, which has not been started. On 2026-12-28, 353,167 tests passed in the 11,058 pages of the Web Platform
Tests that TWB runs; `tests/wpt/expected.txt` lists what fails. That leaves out the directories of features that TWB does not
have, and those of service workers, which run with `--service-workers` only.

Each milestone ends with something that runs.

| | Deliverable | Done when |
|---|---|---|
| **M0** | Build, CI, pinned dependencies, `base`, test and fuzz harness | A clean checkout builds, and a test program fetches over HTTP/1.1, 2 and 3 |
| **M1** | Processes, IPC, sandbox; window and Vulkan rectangles, images and text | A sandboxed renderer's display list shows on screen, and killing it leaves the browser running |
| **M2** | Network process, fontconfig, HTML parser, DOM, basic CSS, block and inline layout, PNG and JPEG | html5lib tree tests pass, and a static article page is readable with working links and scrolling |
| **M3** | Restarting a crashed GPU process, tabs, address bar, history, bookmarks and their bar, settings, incognito; cookies and HTTP cache | Tabs crash independently, and an incognito session leaves no trace in the profile directory |
| **M4** | JavaScript core: parser, VM, GC, ES2015+ builtins, promises | An agreed share of test262 passes, and the GC survives stress mode |
| **M5** | DOM bindings, events, timers, `fetch`, localStorage, forms | A login form and a small JS app work, including `storage` events between tabs |
| **M5b** | A sandbox from namespaces, with and without Landlock; Wayland as well as X11, chosen at the start | The sandbox and browser tests pass on kernels with and without Landlock, and the window tests on X11 and Wayland |
| **M6** | CSP, CORS, Trusted Types, SRI, sandboxed frames, ORB | The matching WPT directories pass, and an XSS test corpus is blocked as each policy demands |
| **M6b** (investigate) | A window process that alone has the display connection; the GPU process draws off-screen | The GPU process has no connection to X11 or Wayland, and scrolling is as smooth as before |
| **M6c** | Linux on ARM: seccomp filters, dependencies and CI for aarch64; budgets for start, memory, scrolling and disk writes, measured on a Raspberry Pi 5 | All tests pass on a Pi 5, and the numbers are in the repository |
| **M7** | Flexbox, grid, tables, transforms, animations, `<canvas>` 2D, SVG, GIF, WebP, AVIF | A chosen list of real sites renders acceptably |
| **M7b** | What most sites expect of the DOM: shadow DOM, custom elements, `Range` and editing, streams; workers and service workers, `MessageChannel`, WebSocket, IndexedDB; downloads and uploads | The web apps on the list of sites work, if slowly |
| **M8** | `<video>` and `<audio>` | MP4 and WebM play in sync, with seeking |
| **M8b** | Microphone and camera through PipeWire and V4L2, with permissions | A page shows the camera and records sound after the user has allowed it, and cannot before |
| **M9** | Cross-site iframes in their own processes | A cross-site embed has its own PID, with input and drawing working |
| **M10** | Performance, accessibility, packaging | Budgets for load time, memory and scrolling are set and met |
| **M11** | WebAssembly, first interpreted, and a JIT for it and JavaScript | Large web apps react as fast as people expect; pages can be denied the JIT |
| **M12** | WebGL 2, then WebGPU, in a GPU process apart from the one that has the window | The conformance suites pass to an agreed share, and a page that crashes the driver harms only itself |
| **M13** | WebRTC, Web Serial, WebUSB, gamepads and the like, with permissions | A video call works, and a page can talk to a serial port the user has chosen |
| **M14** | Extensions as Firefox has them (WebExtensions), each in a process of its own; native messaging; security modules (PKCS#11) for client certificates | An ad blocker, a password manager and a login with a Belgian eID work |
| **M15** | Everyday use: session restore, find, zoom, printing, PDF, devtools, import of Firefox bookmarks; DRM with a Widevine module that the user installs (investigate) | TWB is the only browser its author uses for a month |

## 9. Main risks

- **Size.** Web standards are far larger than one project can finish. The list
  of target sites decides what gets built; the specifications decide how.
- **Security.** New engines in C++ will have memory-safety bugs. The sandbox and
  process split limit the damage, but TWB should not be used for sensitive
  accounts until it has had outside review.
- **JavaScript speed.** Until the JIT (M11), heavy web apps will be slow. It needs
  executable memory, which the sandbox denies to renderers today, and is where many
  browser exploits start. It has to be designed together with the sandbox.
- **Graphics for pages.** WebGL and WebGPU hand programs written by pages to the
  graphics driver. Shaders have to be checked and rewritten first. To decide in M12:
  own translators or a library such as ANGLE.
- **Devices.** The browser process opens the one that the user has chosen and passes
  on only that descriptor, so that renderers still open nothing.
- **No Landlock on the Pi.** The kernel of Raspberry Pi OS is built without it (seen on a
  Pi 5 with 6.18). Tabs and decoders lose little, as seccomp keeps them from opening any
  file. The browser, GPU and network processes need another way, see M5b.
- **DRM.** Widevine is closed code from Google. TWB may not ship it, sites may refuse a
  browser they do not know, and there may be no version for every system. It would run
  in a sandboxed process of its own.
- **Smart cards.** The module for an eID talks to the card service through a Unix
  socket, which the network process may not use. It needs a process of its own that
  only signs.
- **Bot checks.** Some sites may reject an unfamiliar browser.
- **Licensing.** TWB is MIT, but FFmpeg is LGPL (GPL with some options), so it
  is linked dynamically and built without GPL parts. H.264, H.265 and AAC may
  need patent licences when distributing binaries.

## Decisions

- C++20 is the implementation language.
- SDL3 and ICU are used as libraries.
- No SQLite; storage is our own (section 5).
- Linux only to start with.
- Third-party cookies are blocked by default, with a setting to allow them.

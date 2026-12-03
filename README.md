# liteapp

[![LiteApp CI](https://github.com/thammegowda/liteapp/actions/workflows/ci.yml/badge.svg)](https://github.com/thammegowda/liteapp/actions/workflows/ci.yml)

LiteApp is a small C++23 and JavaScript SDK for local applications that use a
browser interface without turning into a hosted web service. An application can
ship one HTML/CSS/JavaScript UI, keep its data and compute on the device, and
connect that UI to native desktop code, Wasm/WebGPU workers, or an Android
WebView through the same request/event protocol.

The SDK handles the host plumbing that tends to grow around this architecture:
secure loopback bootstrap on desktop, deterministic embedded assets,
request/event/cancellation channels, binary streaming, in-process native
service sessions, Android WebMessage transport, and lifecycle cleanup. The
application keeps ownership of its UI, service names, schemas, storage model,
and domain logic.

LiteApp has no frontend framework dependency, no daemon, and no required cloud
component. The directory is intentionally self-contained so it can be vendored
or added as a submodule without introducing a package manager into the deployed
application.

## One UI, several execution hosts

| Host | UI delivery | Service transport | Typical execution |
|---|---|---|---|
| Native desktop | Embedded deterministic archive or explicit development manifest | Authenticated same-origin WebSocket | C++ services in the application process |
| Wasm / WebGPU | Static web assets | `MessageTransport` over a dedicated Worker or MessagePort | Wasm, WebGPU, or JavaScript worker services |
| Android | Assets packaged in the APK and loaded from a trusted WebView origin | `AndroidTransport` over an origin-scoped WebMessage port | Kotlin/JNI services or LiteApp's in-process C++ `ServiceSession` |

Every host uses the same versioned request, progress-event, completion,
structured-error, cancellation, and binary-frame model. Host adapters can
change without forcing UI components to learn a second application API. The
[`examples/dual-host`](examples/dual-host/) skeleton demonstrates the desktop,
Wasm, and WebGPU sides of that boundary; Android uses the same browser channel
with a port supplied by its native WebView shell.

## Layout

```text
liteapp/
  cmake/          compiler hardening, resource embedding, and toolchains
  examples/       shared-UI host skeletons and a minimal IDE
  libs/           pinned native dependencies
  src/liteapp/    C++ SDK; paths match namespaces
  tests/          native and browser security/behavior tests
  web/            dependency-free browser channel and host transports; ide/, markdown/ and media/ components
```

Applications include headers such as `liteapp/http/server.h` and link `liteapp::core`, `liteapp::db`, `liteapp::fs`, `liteapp::http`, `liteapp::platform`, `liteapp::process`, `liteapp::vfs`, or `liteapp::workspace`.

Native desktop applications can link `liteapp::app` and call
`run_desktop_application()` after registering their routes. LiteApp owns
bind/start/readiness, optional WebView or browser launch, profile paths, Ctrl-C
and termination signals (`on_stopping` runs before the server stops), and
server shutdown/wait behavior.

Android applications use the core, VFS, and in-process service targets without
building the desktop HTTP, filesystem-watcher, window, or application targets.

When copying `liteapp/` to another repository, copy an initialized working tree
so `libs/json` and `libs/googletest` contain their sources. A containing project
may instead provide its existing `nlohmann_json::nlohmann_json` target and
GoogleTest source.

## Browser application runtime

`web/liteapp.mjs` is a dependency-free browser runtime for applications that
communicate with services through Workers, MessagePorts, desktop WebSockets, or
Android WebMessage ports. It can be used with the C++ libraries or on its own;
it does not assume an application domain, schema, UI framework, storage engine,
or inference runtime.

The browser runtime provides:

- versioned request, event, and cancellation envelopes;
- request IDs and strict per-request event sequencing;
- `AbortSignal` cancellation;
- structured remote errors;
- transferable binary payloads;
- a generic JavaScript service router;
- transports for browser Workers, MessagePorts, WebSockets, and Android
  WebMessage ports; and
- a host-variant client for Android, desktop, Wasm, and WebGPU backends.

Applications register their own method names, validate their own payloads, and
own all business behavior:

```js
import {
    MessageTransport,
    RequestChannel,
    ServiceRouter,
} from './liteapp/web/liteapp.mjs';

const ports = new MessageChannel();
const client = new RequestChannel(new MessageTransport(ports.port1));
const services = new ServiceRouter(new MessageTransport(ports.port2));

services.register('documents.wordCount', ({payload, emit}) => {
    emit('progress', {stage: 'counting'});
    return {words: payload.text.trim().split(/\s+/).length};
});

const result = await client.request(
    'documents.wordCount',
    {text: 'A reusable application service'},
    {onEvent: event => console.log(event.type, event.payload)},
);
```

`MessageTransport` can wrap a `Worker`, `DedicatedWorkerGlobalScope`, or
`MessagePort`. Construct it with `{owned: true}` only when disposing the
transport should also terminate or close the wrapped endpoint. UI, storage,
media, and static/native packaging remain separate optional modules; importing
the channel runtime does not pull them in.

`WebSocketTransport` implements the same transport contract for native desktop
services. `createVariantClient()` selects an Android port, desktop WebSocket, or
Wasm/WebGPU Worker while returning the same `RequestChannel` interface. A UI can
therefore depend on one channel contract while deployment selects the execution
host.

`AndroidTransport` and `connectAndroid()` receive an origin-scoped port
transferred by an Android WebView host. A document-start promise can capture the
port before application modules run, avoiding bootstrap races with top-level
`await`. Protocol envelopes are serialized as JSON strings and binary frames
remain ArrayBuffers. Hosts check document-start script, message-channel, and
`WEB_MESSAGE_ARRAY_BUFFER` support, restrict the port to their packaged
application origin, and fail explicitly when the installed System WebView is
too old.

Native services can link `liteapp::service` and register handlers with the C++
`ServiceRouter`. It uses the same request/event/cancellation envelopes as the
JavaScript `RequestChannel`, runs bounded concurrent handlers, preserves
per-request event ordering, propagates structured errors, and can carry binary
frames beside JSON services.

`ServiceRouter::open()` exposes the same router as an in-process
`ServiceSession`. Embedders feed text and binary messages and provide callbacks
for outbound frames and closure; `run(WebSocket&)` is the desktop adapter over
that session. The router uses a portable cancellation token and builds with the
Android NDK at API 29 without depending on `std::jthread` or an HTTP server.

## Safety Baseline

- C++23, RAII, value types, and explicit `std::expected` results.
- No raw owning pointers, raw allocation, C string manipulation, or shell command construction.
- OS CSPRNGs for capabilities: BCrypt, Security.framework, or `getrandom`.
- Strict warnings as errors, control-flow/stack hardening, and optional ASan/UBSan.
- A one-time launch query token exchanged for a required HttpOnly capability cookie.
- Authenticated same-origin WebSockets with independent text/binary frame limits.
- Host/Origin validation, CSP, cache prevention, and loopback-only local mode.
- Liteapp-owned recursive filesystem events; symlink/reparse traversal is disabled.
- cpp-httplib remains private behind Liteapp request/response types.

## Build

Initialize submodules from the containing repository, then:

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Use the `sanitize` preset on Linux/macOS to run with AddressSanitizer and UndefinedBehaviorSanitizer.

Or use the `Makefile`, which mirrors CI. If `libs/json` and `libs/googletest` are missing, it clones the pinned revisions:

```sh
make test            # C++ and browser tests, example builds, and ASan/UBSan; needs Node >= 20
make test-sanitize   # Run the C++ suite with ASan/UBSan separately
make test NODE=/path/to/node   # override the Node binary
```

`make test` runs ASan/UBSan on Linux and macOS and builds the IDE example on
POSIX platforms. Leak detection is enabled on Linux; Apple's ASan does not
support it.

The `LiteApp CI` workflow runs the complete C++ and browser suites on Linux,
macOS, and Windows, repeats the C++ suite with ASan/UBSan on Linux, builds the
self-contained dual-host skeleton and IDE example (the latter on POSIX), and
uploads one runnable skeleton artifact per native platform.

Apps may opt into `LITEAPP_PORTABLE_RUNTIME` and call `liteapp_portable_runtime(target)` for executable packaging. Linux statically bundles the C++ and compiler runtimes while retaining the system glibc loader and libraries for security updates; a post-link allowlist rejects other shared dependencies. Windows uses the static MinGW runtime. Unsupported platforms fail configuration instead of silently producing a partially portable binary.

## Database

Apps own their schema and migrations; Liteapp owns connection, transaction, binding, and row lifetimes:

```cpp
constexpr std::array schema{
  liteapp::db::Migration{1, "CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT NOT NULL);"},
  liteapp::db::Migration{2, "CREATE INDEX notes_body ON notes(body);"},
};

auto database = liteapp::db::Database::open("app.db");
database->migrate(schema);
database->execute("INSERT INTO notes(body) VALUES (?)", {std::string{"hello"}});

for (const auto& result : database->query("SELECT id, body FROM notes")) {
  if (!result) continue;
  const auto& row = *result;
}
```

`query()` returns `Generator<Result<Row>>`: statements advance only when iterated, and preparation/step failures appear as yielded errors. Supported values are null, 64-bit integer, double, UTF-8 text, and blob. Arbitrary SQL, FTS5, app-declared versioned migrations, and RAII transactions are supported without exposing SQLite handles.

The bundled SQLite database is plaintext. Liteapp builds with in-memory temporary storage, secure deletion, foreign keys, disabled extension loading, and FTS5, but those settings are not encryption. SQLCipher is a future replaceable backend; applications requiring encrypted data must also define OS-backed key storage and recovery.

## Embedded assets

`liteapp_embed_archive()` creates a deterministic ZIP from an explicit file list
and links it into a target as a native binary resource. macOS and ELF platforms
use assembler `.incbin`; Windows uses a target-named `RCDATA` resource. The C++
compiler sees only a small generated `std::span` accessor and never parses asset
byte initializers. Apps serve those bytes with `HttpServer::serve_archive()`, or
open them with `liteapp::vfs::FileSystem::from_zip()` to add routes such as
`serve_file()` before `serve_static()`. ZIP contents are validated and expanded into
shared memory on the first request; nothing is extracted to disk.
Call `liteapp_link_embedded_resources(final_executable)` after creating each
desktop executable. It is a no-op on macOS and ELF platforms; on Windows it
adds every target-named `RCDATA` file directly to the final link, as required
by the Visual Studio resource toolchain.

An asset manifest lists every served file once, as `PATH` or `ROUTE<TAB>PATH`
per line (`#` starts a comment). `liteapp_embed_manifest(TARGET … MANIFEST …
BASE …)` embeds exactly those files at their routes, and a development server
can serve the same manifest from a checkout with
`HttpServer::serve_manifest(base, manifest)`, so both builds serve identical
URLs and UI edits need only a page reload. Relative routes share the route
prefix, `index.html` is also served at the prefix root, and MIME types are
inferred; `serve_files()` does the same for an explicit list.

## WebSockets

`HttpServer::websocket()` registers a same-port WebSocket endpoint. Local-access
Host, Origin, and capability-cookie checks run before the upgrade. The handler
receives a `liteapp::WebSocket` with typed text/binary reads, serialized sends,
configured message-size limits, and explicit close handling. Application
protocols remain responsible for request IDs, sequencing, bounded work queues,
and cancellation.

`FileSystem::read()` returns immutable shared bytes plus normalized path, leaf name, extension, media type, optional text encoding, and byte size. `FileSystem::stat()` returns the same metadata without exposing archive-library types. Binary images, fonts, WebAssembly, and other raw assets use the same API as text resources.

```cmake
liteapp_embed_archive(
  TARGET example_web
  NAMESPACE example::embedded_web
  HEADER example/embedded_web.h
  ROOT "${CMAKE_CURRENT_SOURCE_DIR}/web"
  FILES app.js index.html styles.css
)
```

```cpp
auto assets = liteapp::vfs::FileSystem::from_zip(example::embedded_web::archive());
server.serve_file(R"(/project/thread/[1-9][0-9]*)", *assets, "index.html");
server.serve_static(*assets);
```

The VFS rejects absolute, parent-relative, duplicate, encrypted, unsupported, oversized, and malformed entries before exposing content. Apps can lower the default archive, file-count, file-size, expanded-size, and path-length limits.

## Background jobs

`liteapp::process` runs long commands (dev servers, renders, transcodes, exports) without blocking the app, and makes
sure they never outlive it. POSIX; other platforms build stubs that report `unsupported`.

```cpp
auto jobs = liteapp::process::Jobs::open(project_dir);  // Result<std::unique_ptr<Jobs>>
auto id = (*jobs)->start({.arguments = {"ffmpeg", "-i", "in.mov", "out.mp4"},
                          .environment = {{"AV_LOG_FORCE_NOCOLOR", "1"}}});
auto page = (*jobs)->read_output(*id, {.offset = 0, .wait = std::chrono::seconds(1)});
// page->text, page->next_offset, page->job.running(), page->job.exit_code
(*jobs)->stop(*id);  // SIGTERM, grace period, then SIGKILL of the whole process group
```

- Each job runs in its own process group with stdout and stderr combined in a private, size-capped log that
  `read_output` pages by byte offset. `list()` reports every job; `write_input` feeds jobs started `interactive`.
- `Jobs::ForegroundWait` and `yield_foreground()` let a caller block on a job and later release it to keep running in
  the background (a "Ctrl-B" key).
- Destroying `Jobs` stops every job and removes its logs. `liteapp/process/child_groups.h` covers exits that skip
  destructors: `kill_child_groups()` is async-signal-safe, and `kill_child_groups_on_fatal_signals()` installs it for
  signals the app leaves at their default. `liteapp::app` calls it on a second Ctrl-C. After a crash or `SIGKILL`, the
  next `Jobs::open` stops the jobs the dead process left behind. Other code that starts process groups can
  `register_child_group` them too.

## Workspaces and IDE components

LiteApp includes the pieces of a light local IDE so applications (coding agents, notebooks, document tools) can
show and edit a project directory without building an editor stack. [`examples/ide`](examples/ide/) composes them
into a working file tree, tabbed editor with Git diffs, and terminal in about a hundred lines of application code.

Native (`liteapp::workspace`, POSIX; other platforms build stubs that report `unsupported`):

- `Workspace` confines every operation to one directory. Paths are resolved component by component from an open
  root descriptor without following symlinks; absolute paths, `..` and `.git` are rejected. It lists, reads
  (whole files or UTF-8-safe pages), atomically writes with modification-time conflict checks, creates
  directories, and runs programs with a timeout, an output cap and process-group cleanup. It is not an OS sandbox:
  programs run with the user's privileges.
- `Git` reports `git status` relative to the workspace and reads committed text at `HEAD`.
- `Terminals` runs interactive shells on pseudo-terminals, one reader thread each.
- `WorkspaceServices` exposes file, Git and terminal operations as `fs.*`, `git.*` and `terminal.*` service methods
  (documented in `workspace/services.h`); `liteapp::EventHub` (`liteapp::service`) broadcasts application events to every open
  page and can replay a running operation to a page that connects late.

Browser (`web/ide/`, plain ES modules; DOM elements and the call function are passed in). They pair with
`web/host/connection.mjs`: a `Connection` with heartbeats, reconnection and broadcast events over the desktop
WebSocket (or any transport an `open` function returns), whose `call` the components use.

| Module | Provides |
|---|---|
| `file-tree.mjs` | `FileTree` over `fs.list` with status badges; `renderChanges()` for grouped change lists |
| `editor.mjs` | `Editor`: CodeMirror tabs, save with conflict resolution, side-by-side and inline diffs |
| `terminal.mjs` | `TerminalPanel`: xterm.js over the terminal service |
| `theme.mjs`, `splitters.mjs`, `ide.css` | dark/light/system themes, resizable panes, and the shared chrome styles |

CodeMirror and xterm.js insert style sheets at run time, so a page using them needs `style-src 'self'
'unsafe-inline'` in its content security policy.

## Markdown

`web/markdown/markdown.mjs` renders untrusted text, such as model output, into sanitized HTML (DOMPurify):
GitHub-flavored Markdown (marked), syntax-highlighted code with Copy buttons (highlight.js), and LaTeX math
(`$…$`, `$$…$$`, `\(…\)`, `\[…\]`) rendered by Temml as native MathML, so no math fonts or layout scripts are
needed. A dollar sign followed by a space or a digit after the closing sign stays text, so prices are not mistaken
for math. `renderStreamingMarkdown()` renders text as it arrives and holds back an unfinished code block or display
formula until it closes. Applications can render diagram code blocks (for example Mermaid) through a
`renderDiagram` hook. Include `web/markdown/markdown.css` for math, highlighting and code-block styles; it follows
`data-theme="dark"|"light"` on `<html>` when set and the system color scheme otherwise.

## Media

`web/media/` holds the browser plumbing for speech and vision apps:

- `audio.mjs`: `openMicrophone({onFrame})` captures 20 ms frames of 16 kHz mono Int16 PCM through
  `capture-worklet.mjs`, which mixes, low-pass filters and downsamples. `openPlayer()` opens a resumed audio context with
  a streaming `playback-worklet.mjs` node that queues Float32 chunks, pauses and resumes, and reports buffered frames,
  tagged segments and drain. `resample()` and `pcm16ToFloat32()` convert between rates and formats.
- `images.mjs`: `prepareImage(file)` returns a PNG or JPEG Blob, re-encoding other formats and downscaling large images.
- `base64.mjs`: base64 and data URL conversion for binary data in JSON messages.

The worklets load relative to `audio.mjs`, so serve `media/` as one directory.

## Vendored browser libraries

Every library under `web/libs/` is checked in, so building and running an application never needs Node.js or
network access:

| Directory | Contents | License |
|---|---|---|
| `codemirror/` | 19 `@codemirror/*` packages (`VERSIONS`) bundled into one minified ES module | MIT |
| `xterm/` | `@xterm/xterm` and `@xterm/addon-fit`, unmodified | MIT |
| `marked/` | `marked` `lib/marked.esm.js`, unmodified | MIT |
| `dompurify/` | `dompurify` `dist/purify.es.mjs`, unmodified | Apache-2.0 OR MPL-2.0 |
| `highlightjs/` | `@highlightjs/cdn-assets` `es/highlight.min.js`, unmodified | BSD-3-Clause |
| `temml/` | `temml` `dist/temml.mjs` minified, with `Temml-Local.css` (as `temml.css`) and `Temml.woff2` | MIT |

[`web/tools/vendor/package.json`](web/tools/vendor/package.json) pins exact versions and `package-lock.json` their
archive integrity. To update, change the pins and run `cd web/tools/vendor && npm ci --ignore-scripts &&
node build.mjs`, then commit the regenerated `web/libs/` with the lock file.

## Filesystem events

`liteapp::fs::Watcher` watches one or more directory trees recursively and reports normalized add, remove, modify, move, or rescan events. Liteapp owns its inotify, IOCP, and FSEvents backends. The first version intentionally has no polling fallback; applications can remain usable through explicit reload or refresh behavior if native watcher setup fails.

Liteapp is licensed under the MIT License; see `LICENSE`. Third-party licenses remain beside their dependencies under `libs/`.
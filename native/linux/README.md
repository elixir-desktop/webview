# Linux host (WebKitGTK)

C++ executable `DesktopWebView` supporting both:

- **GTK 3 + WebKit2GTK 4.0 / 4.1** (`EDW_GTK=3`) — targets **Ubuntu 20.04 LTS** (glibc 2.31, matching Steam's Linux support baseline) and Debian Bullseye+.
- **GTK 4 + WebKitGTK 6** (`EDW_GTK=4`) — targets Ubuntu 24.04+.

By default (`EDW_GTK=AUTO`), CMake prefers GTK 4 + WebKitGTK 6 when installed and falls back to GTK 3 + WebKit2GTK 4.1/4.0.

## Distro packages

### Ubuntu 20.04 LTS baseline (Steam Linux reference, GTK 3 + WebKit2GTK 4.0)

Build:

```text
build-essential cmake pkg-config
libgtk-3-dev
libwebkit2gtk-4.0-dev
libnotify-dev
libjson-glib-dev
```

Runtime (same SONAMEs, bundled by `desktop_deployment` for `:host_first` installers):
`libgtk-3-0`, `libwebkit2gtk-4.0-37`, `libnotify4`, `libjson-glib-1.0-0`.

### Ubuntu 24.04 / noble (GTK 4 + WebKitGTK 6)

Build:

```text
build-essential cmake pkg-config
libgtk-4-dev
libwebkitgtk-6.0-dev
libnotify-dev
libjson-glib-dev
```

Runtime (same SONAMEs): `libgtk-4-1`, `libwebkitgtk-6.0-4`, `libnotify4`,
`libjson-glib-1.0-0`.

Tray: Implemented directly via GDBus (`org.kde.StatusNotifierItem` +
`com.canonical.dbusmenu`) with `GdkPixbuf` `IconPixmap` support and zero GTK 3
AppIndicator dependency, so it works uniformly in both GTK 3 and GTK 4 builds and
degrades gracefully when no session D-Bus is running.

## Build

```bash
# from repo root (auto-detects GTK4 or GTK3)
./scripts/build_linux.sh

# force GTK 3 / WebKit2GTK 4.0
EDW_GTK=3 ./scripts/build_linux.sh

# or manually
cmake -S native/linux -B native/linux/build -DCMAKE_BUILD_TYPE=Release
cmake --build native/linux/build
```

Output is copied to `priv/native/linux/DesktopWebView` for local/CI use.
Release artifact name: `DesktopWebView-linux-x86_64` (see [packaging.md](../../docs/packaging.md)).

## Run (dev / E2E)

```bash
./priv/native/linux/DesktopWebView --edw-no-beam --edw-test-rpc --edw-port=0
# prints: listening <port>
```

Headless CI needs a display (`xvfb-run` or a pre-set `DISPLAY`) and `dbus-run-session` for SNI tray tests.

## HTML file inputs and file-manager drops

WebKitGTK's asynchronous `run-file-chooser` default handler serves
`<input type="file">`. It handles single files, multiple files, directories,
and cancellation without using the `dialog.choose_file` RPC.

File-manager drops are also required. Keep WebKitGTK's normal drag handling
enabled so file URLs reach the page as a `drop` event with
`dataTransfer.files`. Do not replace the page drop with `dialog.choose_file`.

The shared E2E checks the fixture DOM, but it cannot drive a native picker.
Manually verify selection and cancellation with
`test/fixtures/file_input.html`. The chooser uses the GTK desktop portal when
the desktop session provides one. File-manager drop checks also need an
interactive display.

## Structure

| Path | Role |
|------|------|
| `CMakeLists.txt` | CMake project (`EDW_GTK=AUTO\|3\|4`) |
| `src/` | Host sources (config, RPC, windows, SNI tray, dispatch) |

Do not add a native unit-test suite; exercise the binary from Elixir E2E (`mix test.e2e`).

## Specs

- [Porting guide](../../docs/porting.md)
- [Protocol](../../docs/protocol.md)
- [Packaging](../../docs/packaging.md)
- [Status](../../docs/status/linux.md)

# Status — Linux (WebKitGTK)

States: `done` | `partial` | `todo` | `n/a`

Host: GTK 3 + WebKit2GTK 4.0/4.1 (`EDW_GTK=3`, Ubuntu 20.04+ / Steam Linux baseline)
or GTK 4 + WebKitGTK 6 (`EDW_GTK=4`, Ubuntu 24.04+) under `native/linux/`.
CMake (`EDW_GTK=AUTO`) prefers GTK 4 + WebKitGTK 6 when present and falls back to
GTK 3 + WebKit2GTK 4.1/4.0. Local/CI uses `./scripts/build_linux.sh` →
`priv/native/linux/DesktopWebView` or `DESKTOP_WEBVIEW_BINARY`.

| Feature | Status | Notes |
|---------|--------|-------|
| TCP listen + `listening <port>` | done | |
| `initialize` + capabilities | done | `platform: "linux"` |
| `--edw-no-beam` / argv strip | done | |
| Ini + defaults | done | `<exe_basename>.ini` then `DesktopWebView.ini` beside executable |
| Lifetime reconnect | done | default |
| Lifetime coupled | done | |
| Window open/show/hide/title/min size | done | |
| Multi-window (ids) | done | |
| Close veto → Elixir | done | |
| Raise / iconize / shown / active | done | |
| Webview loadURL / reload / current URL | done | |
| Webview rebuild | done | |
| New window → external open | done | `xdg-open` with sanitized env (fallback `g_app_info_launch_default_for_uri`) |
| Context menu disable | done | |
| Menubar from DOM | done | `GtkMenuBar` (GTK 3) / `GtkPopoverMenuBar` (GTK 4) + `menu.update` refresh |
| Tray / status item | done | Native GDBus `org.kde.StatusNotifierItem` + `com.canonical.dbusmenu` (degrades gracefully without session bus) |
| Apple menu | n/a | successful no-op |
| Notifications | done | libnotify (`default` action → click, `closed` → dismiss, `notification.close`) |
| Icons from path / PNG | done | `GdkPixbuf` (window icon on GTK 3 + SNI `IconPixmap`) |
| Native dialogs (`dialog.choose_file/dir/prompt`) | done | Async `GtkFileChooserDialog`/`GtkDialog` (GTK 3) and `GtkFileDialog`/`GtkWindow` (GTK 4) |
| OS events (reopen, open url/file) | partial | `system.open_url` + cold-start `EDW_ARG_1..4` + single-instance `activate` done; `.desktop` open-file drops TBD |
| Locale / os_description | done | |
| Permission policy hybrid | done | |
| Microphone in webview | done | E2E via test RPC + fixture |
| Camera in webview | done | E2E via test RPC + fixture |
| HTML `<input type=file>` and file-manager drag-and-drop | partial | WebKitGTK default chooser and drag handling; native picker and file-manager checks pending |
| Test RPC channel | done | `--edw-test-rpc` |
| `--edw-rpc` (control socket) | done | One-shot `instance.eval` → `rpc.eval`; [feature-edw-rpc.md](../specs/feature-edw-rpc.md) |
| Single-instance lock + activate | done | [feature-single-instance.md](../specs/feature-single-instance.md) |
| Host-driven BEAM restart + backoff | done | Reset counters on `initialize`; shared E2E |
| Startup recovery script and `--edw-recover` | done | Mix `eval`; [feature-beam-restart.md](../specs/feature-beam-restart.md) |
| Release artifact download | todo | |
| CI build | done | Ubuntu 20.04 (GTK 3 + WebKit2GTK 4.0) + Ubuntu latest (GTK 4 + WebKitGTK 6) under Xvfb + D-Bus |

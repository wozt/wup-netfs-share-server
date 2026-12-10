# NetFS Share

GTK configuration app + standalone file server for sharing a folder with
the **Wii U GamePad** over the local network (NetFS protocol, `/net` VFS).

Built to the [WOZT GTK Standard](https://github.com/wozt/wozt-gtk-standard)
v1.3: 7 JSON themes, 9 languages, borderless window with custom chrome,
system-tray icon with live status.

## Components

| Binary | Role |
|---|---|
| `netfs-share` | GTK3 companion app — pick folder, start/stop server, browse files, live stats |
| `netfs-server` | Headless daemon — the actual NetFS TCP server (usable without the GUI) |

The app spawns `netfs-server` and controls it over a Unix socket
(`--control-socket`): stats polling, port negotiation, clean stop.

## Features

- **Top bar**: folder picker (entry + Browse…), Save, Start/Stop sharing
- **Explorer**: icon view of the shared folder — `.wup` files show their
  embedded 64×64 icon plus name/author/version/description
- **Info bar**: description + size of the selected item
- **Tray icon**: orange while loading, neutral while running,
  green blinking while transfers are active; left-click shows the window,
  right-click menu (show / start-stop / quit)
- **Single instance**: second launch raises the existing window
- **Starts minimized** to the tray (`--show` to open immediately)
- Server options: port, access token, read-write mode
- Protocol-compatible with the Python reference server
  (`wup-homebrew/tools/netfs-server`)

## Build

```sh
sudo apt install build-essential pkg-config libgtk-3-dev libjson-glib-dev \
    libgdk-pixbuf-2.0-dev librsvg2-dev xvfb
make            # -> build/netfs-share + build/netfs-server
make install    # -> /usr/local (PREFIX=/opt/local to override)
```

## Run

```sh
./build/netfs-share            # starts in the tray
./build/netfs-share --show     # opens the window immediately
NETFS_SERVER_BIN=./build/netfs-server ./build/netfs-share   # explicit daemon path
```

Headless use — no GUI at all:

```sh
./build/netfs-server --root /path/to/share --host 0.0.0.0 --port 8734 \
    [--token SECRET] [--read-write] [--daemon]
```

On the GamePad: *Settings → Network Storage* → server IP, port `8734`,
token if configured.

## Tests

```sh
make test        # Xvfb self-test + i18n coverage + wire-protocol tests
```

`tools/test_netfs_proto.py` starts the daemon and exercises the full framed
protocol: AUTH/PING/STAT/OPENDIR/READDIR/OPEN/READ/WRITE/CLOSE/DELETE,
path-escape (`EACCES`) and missing-path (`ENOENT`) handling.

## AppImage

```sh
LINUXDEPLOY=/path/to/linuxdeploy-x86_64.AppImage bash tools/build-appimage.sh
# -> dist/netfs-share-x86_64.AppImage
```

## CI / releases

`.github/workflows/ci.yml` builds and tests on every push. Pushes to `main`
republish the rolling `nightly` prerelease; version tags (`v*`) create a
proper latest release with the AppImage and a tarball.

## Layout

```
server/    GTK app (main.c, ui.c, ctrl.c, wup_icon.c) + daemon (netfs_server.c)
           + wozt-gtk-standard engine (wozt_ui_standard.c, reference_layout.h)
data/      themes/ languages/ icons/ netfs-share.desktop
tools/     build-appimage.sh, tests, i18n checker
```

License: GPL-3.0-or-later.

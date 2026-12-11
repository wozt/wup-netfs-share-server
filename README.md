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
- **Single instance**: second launch of the same build raises the window;
  a different build is detected and can be restarted cleanly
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
./build/netfs-share --version  # version + git hash of this build
./build/netfs-share --quit     # ask the running instance to close
./build/netfs-share --restart  # ask it to restart this binary (updates)
NETFS_SERVER_BIN=./build/netfs-server ./build/netfs-share   # explicit daemon path
```

After updating the binary, `netfs-share --restart` cleanly swaps the
running instance for the new one (it refuses while transfers are in
flight). A second launch of the *same* build just raises the window; a
different build asks before restarting. Builds older than this mechanism
cannot be managed remotely — close them from the tray icon first.

Headless use — no GUI at all:

```sh
./build/netfs-server --root /path/to/share --host 0.0.0.0 --port 8734 \
    [--token SECRET] [--read-write] [--daemon] [--version]
```

On the GamePad: *Settings → Network Storage* → server IP, port `8734`,
token if configured.

## Tests

```sh
make test        # Xvfb self-test + i18n coverage + wire-protocol tests
```

## AppImage

```sh
LINUXDEPLOY=/path/to/linuxdeploy-x86_64.AppImage bash tools/build-appimage.sh
# -> dist/netfs-share-x86_64.AppImage
```

License: GPL-3.0-or-later.

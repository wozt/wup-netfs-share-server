#!/usr/bin/env bash
# Build the netfs-share x86_64 AppImage.
# Requires linuxdeploy (path via LINUXDEPLOY or PATH).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

if [[ "$(uname -m)" != "x86_64" ]]; then
  echo "AppImage builder targets x86_64 only" >&2; exit 1
fi
LD="${LINUXDEPLOY:-}"
if [[ -z "$LD" ]]; then LD="$(command -v linuxdeploy || true)"; fi
if [[ -z "$LD" || ! -e "$LD" ]]; then
  cat >&2 <<'EOF'
linuxdeploy is required. Get the x86_64 AppImage from:
https://github.com/linuxdeploy/linuxdeploy/releases
Then: LINUXDEPLOY=/path/to/linuxdeploy-x86_64.AppImage bash tools/build-appimage.sh
EOF
  exit 1
fi

make app server

OUT="${OUT_DIR:-$ROOT/dist}"
APPDIR="$OUT/netfs-share.AppDir"
mkdir -p "$OUT"
rm -rf "$APPDIR"

install -Dm755 build/netfs-share  "$APPDIR/usr/bin/netfs-share"
install -Dm755 build/netfs-server "$APPDIR/usr/bin/netfs-server"
install -Dm644 data/netfs-share.desktop \
    "$APPDIR/usr/share/applications/netfs-share.desktop"
install -Dm644 data/icons/netfs-share-256.png \
    "$APPDIR/usr/share/icons/hicolor/256x256/apps/netfs-share.png"
install -Dm644 data/icons/netfs-share.svg \
    "$APPDIR/usr/share/icons/hicolor/scalable/apps/netfs-share.svg"
install -Dm644 data/icons/netfs-share-256.png "$APPDIR/netfs-share.png"
mkdir -p "$APPDIR/usr/share/netfs-share"
cp -a data/themes data/languages data/icons "$APPDIR/usr/share/netfs-share/"
# symbolic icons used by the UI (hicolor only — keeps the image small)
if [[ -d /usr/share/icons/hicolor ]]; then
  mkdir -p "$APPDIR/usr/share/icons/hicolor"
  cp -a /usr/share/icons/hicolor/. "$APPDIR/usr/share/icons/hicolor/"
fi
find "$APPDIR/usr/share/icons" -name icon-theme.cache -delete 2>/dev/null || true

# pixbuf loaders (PNG at minimum) so icons render inside the image
PIXBUF_DIR="$(pkg-config --variable=gdk_pixbuf_moduledir gdk-pixbuf-2.0)"
PIXBUF_QUERY="$(pkg-config --variable=gdk_pixbuf_query_loaders gdk-pixbuf-2.0)"
[[ -x "$PIXBUF_QUERY" ]] || PIXBUF_QUERY="$(dirname "$PIXBUF_DIR")/gdk-pixbuf-query-loaders"
shopt -s nullglob
# PNG is built into gdk-pixbuf; only the SVG loader is needed for
# symbolic theme icons. App/.wup icons are PNG or raw RGB565.
loaders=("$PIXBUF_DIR"/*svg*.so)
(( ${#loaders[@]} >= 0 ))
loader_args=()
for loader in "${loaders[@]}"; do loader_args+=(--library "$loader"); done
"$PIXBUF_QUERY" "${loaders[@]}" \
  | sed "s|$PIXBUF_DIR/|@APPDIR@/usr/lib/|g" \
  > "$APPDIR/usr/share/netfs-share/pixbuf-loaders.cache.in"

cat > "$OUT/netfs-share-AppRun" <<'LAUNCHER'
#!/bin/sh
set -eu
APPDIR="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
export APPDIR
export LD_LIBRARY_PATH="$APPDIR/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export XDG_DATA_DIRS="$APPDIR/usr/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
export WOZT_DATA_DIR="$APPDIR/usr/share/netfs-share"
export GDK_PIXBUF_MODULEDIR="$APPDIR/usr/lib"
cache="$(mktemp "${TMPDIR:-/tmp}/nfs-pixbuf.XXXXXXXX")"
trap 'rm -f "$cache"' EXIT
escaped="$(printf '%s' "$APPDIR" | sed 's/[\\&|]/\\&/g')"
sed "s|@APPDIR@|$escaped|g" \
    "$APPDIR/usr/share/netfs-share/pixbuf-loaders.cache.in" > "$cache"
export GDK_PIXBUF_MODULE_FILE="$cache"
exec "$APPDIR/usr/bin/netfs-share" "$@"
LAUNCHER
chmod 755 "$OUT/netfs-share-AppRun"

chmod -R a+rX "$APPDIR"

export OUTPUT="${OUTPUT:-$OUT/netfs-share-x86_64.AppImage}"
# Keep the host GLib/GIO module ABI coherent: bundling glib breaks host
# GIO modules (gvfs etc.) that expect the system libglib.
exclude=()
for pattern in 'libglib-2.0.so*' 'libgio-2.0.so*' 'libgobject-2.0.so*' \
    'libgmodule-2.0.so*' 'libgthread-2.0.so*' 'libffi.so*' \
    'libpcre2-*.so*' 'libmount.so*' 'libblkid.so*' \
    'libstdc++.so*' 'libgcc_s.so*' 'libzstd.so*' 'libexpat.so*'; do
  exclude+=("--exclude-library=$pattern")
done
"$LD" "${exclude[@]}" \
   --appdir "$APPDIR" \
   --executable "$APPDIR/usr/bin/netfs-share" \
   --executable "$APPDIR/usr/bin/netfs-server" \
   "${loader_args[@]}" \
   --custom-apprun "$OUT/netfs-share-AppRun" \
   --desktop-file "$APPDIR/usr/share/applications/netfs-share.desktop" \
   --icon-file "$APPDIR/usr/share/icons/hicolor/256x256/apps/netfs-share.png" \
   --output appimage
printf '\nCreated: %s\n' "$OUTPUT"

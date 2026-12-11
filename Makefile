# NetFS Share — GTK companion app + standalone netfs-server daemon
# Standard: wozt-gtk-standard v1.3

CC      ?= cc
.DEFAULT_GOAL := all
CFLAGS  ?= -O2 -Wall -Wextra
PKGS    := gtk+-3.0 json-glib-1.0 gdk-pixbuf-2.0 gio-2.0 glib-2.0
SPKGS   := glib-2.0 gio-2.0
CFLAGS  += $(shell pkg-config --cflags $(PKGS))
LDLIBS  := $(shell pkg-config --libs $(PKGS)) -lpthread
SLDLIBS := $(shell pkg-config --libs $(SPKGS)) -lpthread

VERSION := 1.1.0
GIT_HASH := $(shell git rev-parse --short=7 HEAD 2>/dev/null || echo nogit)
APP_NAME := netfs-share
SRV_NAME := netfs-server

APP_SRC := server/main.c server/ui.c server/ctrl.c server/wup_icon.c \
           server/fileops.c server/wozt_ui_standard.c
SRV_SRC := server/netfs_server.c

BUILD   := build
APP_BIN := $(BUILD)/$(APP_NAME)
SRV_BIN := $(BUILD)/$(SRV_NAME)

# Provenance stamp: regenerated every run but only rewritten when the
# version or commit actually changed, so `make` rebuilds the binaries
# exactly when the build identity changes — never stale, never noisy.
# Archive builds without .git get the explicit "nogit" fallback.
BUILD_INFO := $(BUILD)/build_info.h
$(BUILD_INFO): FORCE
	@mkdir -p $(BUILD)
	@{ printf '#define BUILD_VERSION "%s"\n' '$(VERSION)'; \
	   printf '#define BUILD_GIT_HASH "%s"\n' '$(GIT_HASH)'; \
	   printf '#define BUILD_VERSION_STRING "%s (%s)"\n' \
	          '$(VERSION)' '$(GIT_HASH)'; } > $@.tmp
	@cmp -s $@.tmp $@ 2>/dev/null || mv $@.tmp $@
	@rm -f $@.tmp
FORCE:

DATA_DIR := data
DESTDIR  ?=
PREFIX   ?= /usr/local

.PHONY: all app server install uninstall test self-test clean check-i18n appimage

all: app server

server: $(SRV_BIN)
$(SRV_BIN): $(SRV_SRC) server/netfs_server.h $(BUILD_INFO)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -I$(BUILD) $< -o $@ $(SLDLIBS)

app: $(APP_BIN)
$(APP_BIN): $(APP_SRC) server/app.h server/ctrl.h \
            server/wup_icon.h server/wozt_ui_standard.h server/fileops.c \
            server/reference_layout.h $(BUILD_INFO)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -I$(BUILD) $(APP_SRC) -o $@ $(LDLIBS)

install: all
	install -Dm755 $(APP_BIN) $(DESTDIR)$(PREFIX)/bin/$(APP_NAME)
	install -Dm755 $(SRV_BIN) $(DESTDIR)$(PREFIX)/bin/$(SRV_NAME)
	install -Dm644 $(DATA_DIR)/themes/*.json \
	    $(DESTDIR)$(PREFIX)/share/$(APP_NAME)/themes/
	install -Dm644 $(DATA_DIR)/languages/*.json \
	    $(DESTDIR)$(PREFIX)/share/$(APP_NAME)/languages/
	install -Dm644 $(DATA_DIR)/icons/* \
	    $(DESTDIR)$(PREFIX)/share/$(APP_NAME)/icons/
	install -Dm644 $(DATA_DIR)/netfs-share.desktop \
	    $(DESTDIR)$(PREFIX)/share/applications/netfs-share.desktop
	for s in 16 22 24 32 48 64 128 256; do \
	    install -Dm644 $(DATA_DIR)/icons/netfs-share-$$s.png \
	        $(DESTDIR)$(PREFIX)/share/icons/hicolor/$${s}x$${s}/apps/netfs-share.png; \
	done
	install -Dm644 $(DATA_DIR)/icons/netfs-share.svg \
	    $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/netfs-share.svg

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(APP_NAME) \
	      $(DESTDIR)$(PREFIX)/bin/$(SRV_NAME)
	rm -rf $(DESTDIR)$(PREFIX)/share/$(APP_NAME)
	rm -f $(DESTDIR)$(PREFIX)/share/applications/netfs-share.desktop
	rm -rf $(DESTDIR)$(PREFIX)/share/icons/hicolor/*/apps/netfs-share.png \
	       $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/netfs-share.svg

test: self-test check-i18n proto-test

self-test: app server
	xvfb-run -a env NETFS_SERVER_BIN=$(CURDIR)/$(SRV_BIN) \
	    WOZT_DATA_DIR=$(CURDIR)/$(DATA_DIR) \
	    $(APP_BIN) --self-test

check-i18n:
	python3 tools/check-wozt-translations.py

proto-test: server
	python3 tools/test_netfs_proto.py

appimage: app server
	tools/build-appimage.sh

clean:
	rm -rf $(BUILD)

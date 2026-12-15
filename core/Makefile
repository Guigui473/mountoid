# Mountoid — mountoid-fs helper
# SPDX-License-Identifier: GPL-3.0-or-later
#
#   make            build build/mountoid-fs (libmtp + libfuse3)
#   make MOCK=1     build without libmtp (test backend only)
#   make test       run the FUSE test-suite against the mock backend (Linux)

VERSION ?= $(shell cat ../VERSION 2>/dev/null || echo 0.1.0)
CC      ?= cc
PKG     ?= pkg-config

UNAME_S := $(shell uname -s)

CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -pthread \
           -DMOUNTOID_VERSION=\"$(VERSION)\"
LDLIBS  += -pthread

ifeq ($(UNAME_S),Darwin)
# macFUSE installs libfuse3 and its .pc file under /usr/local.
export PKG_CONFIG_PATH := /usr/local/lib/pkgconfig:$(PKG_CONFIG_PATH)
endif

FUSE_CFLAGS := $(shell $(PKG) --cflags fuse3 2>/dev/null)
FUSE_LIBS   := $(shell $(PKG) --libs fuse3 2>/dev/null)
ifeq ($(strip $(FUSE_LIBS)),)
ifeq ($(UNAME_S),Darwin)
FUSE_CFLAGS := -I/usr/local/include/fuse3
FUSE_LIBS   := -L/usr/local/lib -lfuse3
else
$(error libfuse3 not found: install libfuse3-dev (Linux) or macFUSE (macOS))
endif
endif

SRC := src/main.c src/fs.c src/events.c src/backend_mock.c src/unorm.c

ifeq ($(MOCK),1)
MTP_CFLAGS :=
MTP_LIBS   :=
LIBMTP_OBJ :=
else
# libmtp is built from third_party/libmtp (see its README): Mountoid needs
# PTP calls the shared library does not export. Only libusb is external.
SRC        += src/backend_mtp.c
USB_CFLAGS := $(shell $(PKG) --cflags libusb-1.0)
USB_LIBS   := $(shell $(PKG) --libs libusb-1.0)
ifeq ($(strip $(USB_LIBS)),)
$(error libusb-1.0 not found: brew install libusb (macOS) / apt install libusb-1.0-0-dev)
endif
MTP_CFLAGS := -Ithird_party/libmtp $(USB_CFLAGS) -DHAVE_LIBMTP
MTP_LIBS   := $(USB_LIBS)
ifeq ($(UNAME_S),Darwin)
MTP_LIBS   += -liconv
endif
LIBMTP_SRC := libmtp.c libusb1-glue.c ptp.c unicode.c util.c playlist-spl.c
LIBMTP_OBJ := $(patsubst %.c,build/libmtp/%.o,$(LIBMTP_SRC))
endif

ifeq ($(UNAME_S),Darwin)
# Homebrew libusb lives in /opt/homebrew; macFUSE installs libfuse3 in /usr/local.
LDFLAGS += -Wl,-headerpad_max_install_names
endif

OBJ := $(patsubst src/%.c,build/%.o,$(SRC)) $(LIBMTP_OBJ)

all: build/mountoid-fs

build/%.o: src/%.c src/*.h | build
	$(CC) $(CFLAGS) $(FUSE_CFLAGS) $(MTP_CFLAGS) -c $< -o $@

# Upstream code: build it as upstream does, without our warning flags.
build/libmtp/%.o: third_party/libmtp/%.c third_party/libmtp/*.h | build
	@mkdir -p build/libmtp
	$(CC) -O2 -g -std=gnu99 -w $(MTP_CFLAGS) -c $< -o $@

build/mountoid-fs: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(FUSE_LIBS) $(MTP_LIBS) $(LDLIBS)

build:
	mkdir -p build

test: build/mountoid-fs
	./tests/run_tests.sh ./build/mountoid-fs

clean:
	rm -rf build

.PHONY: all test clean

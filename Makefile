# Copyright (C) 2026 Robert Amstadt
# SPDX-License-Identifier: GPL-3.0-only

# Native (host) build of USB Aux Out, for testing on the development machine.
# The build that ships to the MOD device is ./build-mod.sh - it cross-compiles
# with the LoopPad rootfs toolchain and packages a tarball.
#
#   make            native bundle in usb_aux.lv2/
#   make verify     load the native bundle with lilv and check it
#   make install    copy the bundle to ~/.lv2
#   make images     regenerate the modgui screenshot and thumbnail
#   make clean
#
# There is no `make test` yet: the offline checks are still to be written.

CC = gcc
# -std=gnu11 and not c99: the engine needs <stdatomic.h>, <pthread.h>
# and the __atomic builtins aux_engine.c is written against.
# -I is not optional either: usb_aux.c includes <lv2/core/lv2.h>, which lives
# under /usr/include on a machine with lv2-dev installed but is not something
# the compiler finds by itself on every distribution.
CFLAGS = -Wall -Wextra -std=gnu11 -fPIC -DPIC -O3 -ffast-math \
         -fvisibility=hidden -I/usr/include
LDFLAGS = -shared -Wl,-z,nodelete -Wl,--no-undefined

BUNDLE = usb_aux.lv2
PLUGIN = usb_aux.so
SRC = usb_aux.c aux_engine.c
OBJ = usb_aux.o aux_engine.o

# Everything that goes in the bundle. modgui/ is a directory, so it is handled
# separately below - the .ttl files are the only flat ones.
TTL = manifest.ttl usb_aux.ttl modgui.ttl

all: $(BUNDLE)

$(BUNDLE): $(PLUGIN) $(TTL) modgui
	mkdir -p $(BUNDLE)
	cp $(PLUGIN) $(TTL) $(BUNDLE)
	cp -r modgui $(BUNDLE)/

# Same libraries as build-mod.sh, so the native and cross links match.
$(PLUGIN): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lm -lpthread -lasound

%.o: %.c aux_engine.h
	$(CC) $(CFLAGS) -c $< -o $@

# --- modgui artwork --------------------------------------------------------
images:
	python3 tools/make-modgui-images.py

# --- lilv verification of the native bundle --------------------------------
# build-mod.sh runs the same check against the cross-built bundle.
verify: $(BUNDLE)
	python3 tools/verify-bundle.py $(BUNDLE)

install: $(BUNDLE)
	mkdir -p $(HOME)/.lv2
	cp -r $(BUNDLE) $(HOME)/.lv2/

clean:
	rm -f $(OBJ) $(PLUGIN)
	rm -rf $(BUNDLE) build-test

.PHONY: all images verify install clean

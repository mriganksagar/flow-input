PREFIX ?= /usr/local
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Ibuild $(shell pkg-config --cflags wayland-client)
LDLIBS += $(shell pkg-config --libs wayland-client) -lm

WP := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
WLR := $(shell pkg-config --variable=pkgdatadir wlr-protocols)
XML := \
	$(WP)/stable/xdg-shell/xdg-shell.xml \
	$(WP)/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml \
	$(WP)/unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml \
	$(WP)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml \
	$(WP)/unstable/pointer-gestures/pointer-gestures-unstable-v1.xml \
	$(WP)/unstable/relative-pointer/relative-pointer-unstable-v1.xml \
	$(WP)/unstable/xdg-output/xdg-output-unstable-v1.xml \
	$(WLR)/unstable/wlr-layer-shell-unstable-v1.xml \
	$(WLR)/unstable/wlr-virtual-pointer-unstable-v1.xml
NAMES := $(basename $(notdir $(XML)))
vpath %.xml $(sort $(dir $(XML)))

HEADERS := $(NAMES:%=build/%.h)
OBJS := build/main.o build/tablet.o $(NAMES:%=build/%.o)

build/flow-input: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)
build/%.h: %.xml | build
	wayland-scanner client-header $< $@
build/%.c: %.xml | build
	wayland-scanner private-code $< $@
build/%.o: src/%.c src/tablet.h src/keymap.h $(HEADERS)
	$(CC) $(CFLAGS) -c -o $@ $<
build/%.o: build/%.c
	$(CC) $(CFLAGS) -c -o $@ $<
build:
	mkdir -p $@
install: build/flow-input
	install -Dm755 $< $(DESTDIR)$(PREFIX)/bin/flow-input
clean:
	rm -rf build
.PHONY: install clean
.SECONDARY:

# Integration test helper; see tests/run.sh
vpath %.xml tests
WLR_VP := build/wlr-virtual-pointer-unstable-v1
VK := build/virtual-keyboard-unstable-v1
build/driver: tests/driver.c $(VK).h $(VK).o $(WLR_VP).h $(WLR_VP).o
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)
build/gesture: tests/gesture.c build/tablet.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

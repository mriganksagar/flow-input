/* Test helper: feeds pointer and keyboard events into a compositor.
 * Reads commands from stdin: m DX DY | b CODE 0/1 | s V120 | f PX (touchpad
 * scroll, 0 = fingers lifted) | k CODE 0/1 |
 * w MS | p (prints "done") */
#define _GNU_SOURCE
#include "virtual-keyboard-unstable-v1.h"
#include "wlr-virtual-pointer-unstable-v1.h"
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

static struct wl_seat *seat;
static struct zwlr_virtual_pointer_manager_v1 *pm;
static struct zwp_virtual_keyboard_manager_v1 *km;

static void global(void *d, struct wl_registry *r, uint32_t id, const char *i,
		uint32_t v) {
	(void)d, (void)v;
	if (!strcmp(i, wl_seat_interface.name))
		seat = wl_registry_bind(r, id, &wl_seat_interface, 1);
	if (!strcmp(i, zwlr_virtual_pointer_manager_v1_interface.name))
		pm = wl_registry_bind(r, id,
				&zwlr_virtual_pointer_manager_v1_interface, 1);
	if (!strcmp(i, zwp_virtual_keyboard_manager_v1_interface.name))
		km = wl_registry_bind(r, id,
				&zwp_virtual_keyboard_manager_v1_interface, 1);
}
static void gone(void *d, struct wl_registry *r, uint32_t id) {
	(void)d, (void)r, (void)id;
}
static uint32_t ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(void) {
	static const char map[] =
		"xkb_keymap { xkb_keycodes { include \"evdev+aliases(qwerty)\" };"
		"xkb_types { include \"complete\" }; xkb_compat { include \"complete\" };"
		"xkb_symbols { include \"pc+us+inet(evdev)\" }; };";
	struct wl_display *dpy = wl_display_connect(NULL);
	if (!dpy)
		return 1;
	const struct wl_registry_listener l = {global, gone};
	wl_registry_add_listener(wl_display_get_registry(dpy), &l, NULL);
	wl_display_roundtrip(dpy);
	if (!seat || !pm || !km)
		return 1;
	struct zwlr_virtual_pointer_v1 *p =
		zwlr_virtual_pointer_manager_v1_create_virtual_pointer(pm, seat);
	struct zwp_virtual_keyboard_v1 *k =
		zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(km, seat);
	int fd = memfd_create("keymap", 0);
	if (write(fd, map, sizeof(map)) != sizeof(map))
		return 1;
	zwp_virtual_keyboard_v1_keymap(k, 1, fd, sizeof(map));
	wl_display_roundtrip(dpy);

	char line[128], c;
	double a, b;
	while (fgets(line, sizeof(line), stdin)) {
		a = b = 0;
		if (sscanf(line, " %c %lf %lf", &c, &a, &b) < 1)
			continue;
		switch (c) {
		case 'm':
			zwlr_virtual_pointer_v1_motion(p, ms(), wl_fixed_from_double(a),
					wl_fixed_from_double(b));
			break;
		case 'b':
			zwlr_virtual_pointer_v1_button(p, ms(), (uint32_t)a, (uint32_t)b);
			break;
		case 's':
			zwlr_virtual_pointer_v1_axis_source(p, 0);
			zwlr_virtual_pointer_v1_axis_discrete(p, ms(), 0,
					wl_fixed_from_double(a / 8), (int)(a / 120));
			break;
		case 'f':
			zwlr_virtual_pointer_v1_axis_source(p, 1);
			if (a)
				zwlr_virtual_pointer_v1_axis(p, ms(), 0, wl_fixed_from_double(a));
			else
				zwlr_virtual_pointer_v1_axis_stop(p, ms(), 0);
			break;
		case 'k':
			zwp_virtual_keyboard_v1_key(k, ms(), (uint32_t)a, (uint32_t)b);
			break;
		case 'p':
			puts("done");
			fflush(stdout);
			continue;
		case 'w':
			usleep((useconds_t)(a * 1000));
			continue;
		}
		if (c != 'k')
			zwlr_virtual_pointer_v1_frame(p);
		wl_display_roundtrip(dpy);
		usleep(5000);
	}
	wl_display_roundtrip(dpy);
	return 0;
}

/* flow-input: push the pointer through a screen edge to control an Android
 * tablet with this computer's mouse and keyboard. */
#define _GNU_SOURCE
#include "keymap.h"
#include "tablet.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>

#include "idle-inhibit-unstable-v1.h"
#include "keyboard-shortcuts-inhibit-unstable-v1.h"
#include "pointer-constraints-unstable-v1.h"
#include "pointer-gestures-unstable-v1.h"
#include "relative-pointer-unstable-v1.h"
#include "wlr-layer-shell-unstable-v1.h"
#include "wlr-virtual-pointer-unstable-v1.h"
#include "xdg-output-unstable-v1.h"

#define UNUSED __attribute__((unused))

static struct {
	enum edge edge;
	char *output;        /* monitor name; NULL = outermost on that side */
	double speed;        /* multiplier for pointer motion on the tablet */
	double push;         /* how far to push past an edge to cross it */
	double entry_gain;   /* tablet pixels per mouse count */
	int detach_after;    /* seconds; 0 = keep the virtual device forever */
	bool natural_scroll; /* content follows the fingers */
	bool flip_x, flip_y; /* reverse swipes with 3 or more fingers */
} cfg = {EDGE_RIGHT, NULL, 1.0, 40, 2.72, 60, false, false, false};

static const char *edge_names[] = {"right", "left", "top", "bottom"};

struct output {
	struct wl_list link;
	struct wl_output *wl;
	struct zxdg_output_v1 *xdg;
	uint32_t id;
	char *name;
	int x, y, w, h;
};

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zwp_pointer_constraints_v1 *constraints;
static struct zwp_relative_pointer_manager_v1 *relative_mgr;
static struct zwp_relative_pointer_v1 *relative;
static struct zwp_pointer_gestures_v1 *gestures_mgr;
static struct zwp_pointer_gesture_swipe_v1 *swipe;
static struct zwp_pointer_gesture_pinch_v1 *pinch;
static double gesture_x, gesture_y;
static int gesture_fingers;
static struct zwp_keyboard_shortcuts_inhibit_manager_v1 *shortcuts_mgr;
static struct zwp_idle_inhibit_manager_v1 *idle_mgr;
static struct zwlr_virtual_pointer_manager_v1 *vpointer_mgr;
static uint32_t vpointer_version;
static struct zxdg_output_manager_v1 *xdg_output_mgr;
static struct wl_list outputs;
static bool outputs_changed, running = true;

/* the invisible strip along the screen edge */
static struct output *strip_output;
static struct wl_surface *strip;
static struct zwlr_layer_surface_v1 *strip_layer;
static int strip_w, strip_h;
static bool pointer_on_strip;
static double strip_x, strip_y;
static uint32_t enter_serial;

static struct tablet tab;

/* capture state */
static bool captured, locked, have_keyboard, placed;
static int64_t captured_at, released_at;
static struct zwp_locked_pointer_v1 *lock;
static struct zwp_keyboard_shortcuts_inhibitor_v1 *shortcuts;
static struct zwp_idle_inhibitor_v1 *idle_inhibitor;
static double entry_frac, push;
static int laptop_buttons;

/* return detection */
static bool at_edge, moved_since_query;
static double edge_dist;         /* estimated tablet pixels to the way back */
static double moved_after_query; /* the same, travelled since asking */
static unsigned away_count, away_at_query, replies_seen;

/* keys currently held, in press order */
static uint8_t mods, held[6];
static uint16_t media_held;
static double scroll_px[2];
static int scroll_120[2];
static uint32_t scroll_source;
static bool scroll_inverted[2], scroll_stopped, scrolling;
static double finger_x, finger_y;

static bool vertical_edge(void) {
	return cfg.edge == EDGE_RIGHT || cfg.edge == EDGE_LEFT;
}

/* How much of a movement points from the laptop towards the tablet. */
static double outward(double dx, double dy) {
	switch (cfg.edge) {
	case EDGE_RIGHT: return dx;
	case EDGE_LEFT: return -dx;
	case EDGE_TOP: return -dy;
	default: return dy;
	}
}

/* Mango runs its own swipe bindings even while forwarding the gesture. Its
 * bindings belong to a key mode, so switch to an empty one while on the
 * tablet. The helper restores the mode when the pipe closes, which also
 * happens if flow-input is killed. */
static int keymode_fd = -1;
static pid_t keymode_pid = -1;

static void keymode_enter(void) {
	int p[2];
	if (!getenv("MANGO_INSTANCE_SIGNATURE") || pipe2(p, O_CLOEXEC) < 0)
		return;
	keymode_pid = fork();
	if (keymode_pid == 0) {
		setsid(); /* survive a Ctrl+C aimed at flow-input */
		dup2(p[0], 0);
		execlp("sh", "sh", "-c",
				"{ mmsg dispatch setkeymode,flow-input; read -r _; "
				"mmsg dispatch setkeymode,default; } >/dev/null 2>&1", NULL);
		_exit(127);
	}
	close(p[0]);
	keymode_fd = p[1];
}

static void keymode_leave(void) {
	if (keymode_fd < 0)
		return;
	close(keymode_fd);
	keymode_fd = -1;
	if (keymode_pid > 0)
		waitpid(keymode_pid, NULL, 0);
}

/* Tablet pixels per laptop pixel, so that a movement that crosses the laptop
 * screen also crosses the tablet at speed 1. */
static double travel(void) {
	double tw = fmax(tab.pos.w, tab.pos.h);
	double lw = strip_output ? fmax(strip_output->w, strip_output->h) : 0;
	return cfg.speed * (tw > 0 && lw > 0 ? tw / lw : 1.8);
}

/* ---- capture ------------------------------------------------------------ */

static void lock_locked(void *d UNUSED, struct zwp_locked_pointer_v1 *l UNUSED) {
	locked = true;
}

static void release(const char *why);

static void lock_unlocked(void *d UNUSED,
		struct zwp_locked_pointer_v1 *l UNUSED) {
	locked = false;
	if (captured)
		release("pointer lock lost");
}

static const struct zwp_locked_pointer_v1_listener lock_listener = {
	.locked = lock_locked, .unlocked = lock_unlocked};

static void capture(void) {
	captured = true;
	locked = have_keyboard = placed = false;
	captured_at = now_ms();
	push = 0;
	at_edge = false;
	replies_seen = tab.replies;
	mods = 0;
	media_held = 0;
	memset(held, 0, sizeof(held));
	entry_frac = vertical_edge() ? strip_y / strip_h : strip_x / strip_w;
	entry_frac = fmax(0, fmin(1, entry_frac));

	tablet_create(&tab);
	keymode_enter();
	if (shortcuts_mgr)
		shortcuts = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
				shortcuts_mgr, strip, seat);
	if (idle_mgr)
		idle_inhibitor =
			zwp_idle_inhibit_manager_v1_create_inhibitor(idle_mgr, strip);
	zwlr_layer_surface_v1_set_keyboard_interactivity(strip_layer,
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	wl_surface_commit(strip);
	wl_pointer_set_cursor(pointer, enter_serial, NULL, 0, 0);
	if (tab.verbose)
		logmsg("-> tablet");
}

/* Puts the laptop pointer just inside the edge, level with where the tablet's
 * cursor left. */
static void warp_back(double frac) {
	if (!vpointer_mgr || vpointer_version < 2)
		return;
	struct zwlr_virtual_pointer_v1 *vp =
		zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(
				vpointer_mgr, seat, strip_output->wl);
	int w = strip_output->w, h = strip_output->h;
	double x = frac * (w - 1), y = frac * (h - 1);
	switch (cfg.edge) {
	case EDGE_RIGHT: x = w - 4; break;
	case EDGE_LEFT: x = 4; break;
	case EDGE_TOP: y = 4; break;
	case EDGE_BOTTOM: y = h - 4; break;
	}
	zwlr_virtual_pointer_v1_motion_absolute(vp, (uint32_t)now_ms(),
			(uint32_t)x, (uint32_t)y, w, h);
	zwlr_virtual_pointer_v1_frame(vp);
	zwlr_virtual_pointer_v1_destroy(vp);
}

static void release(const char *why) {
	if (!captured)
		return;
	captured = false;
	released_at = now_ms();
	push = 0;
	tablet_release_all(&tab);
	gesture_fingers = 0;
	scrolling = false;
	keymode_leave();
	if (lock)
		zwp_locked_pointer_v1_destroy(lock);
	if (shortcuts)
		zwp_keyboard_shortcuts_inhibitor_v1_destroy(shortcuts);
	if (idle_inhibitor)
		zwp_idle_inhibitor_v1_destroy(idle_inhibitor);
	lock = NULL;
	shortcuts = NULL;
	idle_inhibitor = NULL;
	if (strip) {
		zwlr_layer_surface_v1_set_keyboard_interactivity(strip_layer,
				ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
		wl_surface_commit(strip);
		double frac = entry_frac;
		if (tab.pos.valid)
			frac = vertical_edge() ? tab.pos.y / tab.pos.h
								   : tab.pos.x / tab.pos.w;
		warp_back(fmax(0, fmin(1, frac)));
	}
	if (tab.verbose)
		logmsg("<- laptop (%s)", why);
}

/* ---- pointer ------------------------------------------------------------ */

static void ptr_enter(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
	pointer_on_strip = s == strip;
	enter_serial = serial;
	strip_x = wl_fixed_to_double(x);
	strip_y = wl_fixed_to_double(y);
	push = 0;
	laptop_buttons = 0;
}

static void ptr_leave(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t serial UNUSED, struct wl_surface *s UNUSED) {
	pointer_on_strip = false;
	push = 0;
	if (captured && !locked)
		release("pointer left before it was locked");
}

static void ptr_motion(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t t UNUSED, wl_fixed_t x, wl_fixed_t y) {
	strip_x = wl_fixed_to_double(x);
	strip_y = wl_fixed_to_double(y);
}

static void ptr_button(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t serial UNUSED, uint32_t t UNUSED, uint32_t button,
		uint32_t state) {
	bool down = state == WL_POINTER_BUTTON_STATE_PRESSED;
	int bit = (int)button - BTN_LEFT;
	if (bit < 0 || bit > 4)
		return;
	if (!captured) {
		laptop_buttons += down ? 1 : (laptop_buttons > 0 ? -1 : 0);
		return;
	}
	if (placed)
		tablet_button(&tab, bit, down);
}

static void ptr_axis(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t t UNUSED, uint32_t axis, wl_fixed_t v) {
	if (axis < 2)
		scroll_px[axis] += wl_fixed_to_double(v);
}

static void ptr_axis_value120(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t axis, int32_t v) {
	if (axis < 2)
		scroll_120[axis] += v;
}

static void scroll_end(void) {
	if (scrolling)
		tablet_fingers_up(&tab);
	scrolling = false;
}

/* Two-finger scrolling is replayed as two fingers on the virtual touchpad, so
 * Android scrolls smoothly and with momentum. */
static void scroll_fingers(void) {
	double move[2];
	for (int i = 0; i < 2; i++) {
		/* undo the laptop's own natural-scroll setting to get what the fingers
		 * did; OnePlus tablets then scroll the traditional way, where moving
		 * the fingers down shows what is further down */
		bool flip = scroll_inverted[i] != cfg.natural_scroll;
		move[i] = flip ? -scroll_px[i] : scroll_px[i];
	}
	if (move[0] || move[1]) {
		if (!scrolling) {
			finger_x = finger_y = 0;
			scrolling = true;
			tablet_fingers(&tab, 2, 0, 0, 1);
		}
		finger_x += move[WL_POINTER_AXIS_HORIZONTAL_SCROLL];
		finger_y += move[WL_POINTER_AXIS_VERTICAL_SCROLL];
		tablet_fingers(&tab, 2, finger_x, finger_y, 1);
	}
	if (scroll_stopped)
		scroll_end();
}

static void ptr_frame(void *d UNUSED, struct wl_pointer *p UNUSED) {
	bool fingers = scroll_source == WL_POINTER_AXIS_SOURCE_FINGER;
	if (captured && placed && tab.pad_fd >= 0 && (fingers || scroll_stopped)) {
		scroll_fingers();
		memset(scroll_px, 0, sizeof(scroll_px));
		memset(scroll_120, 0, sizeof(scroll_120));
	}
	scroll_stopped = false;
	scroll_source = WL_POINTER_AXIS_SOURCE_WHEEL;
	double notch[2];
	for (int i = 0; i < 2; i++) {
		notch[i] = scroll_120[i] ? scroll_120[i] / 120.0 : scroll_px[i] / 15.0;
		scroll_120[i] = 0;
		scroll_px[i] = 0;
	}
	if (captured && placed && (notch[0] || notch[1]))
		tablet_scroll(&tab, notch[WL_POINTER_AXIS_HORIZONTAL_SCROLL],
				notch[WL_POINTER_AXIS_VERTICAL_SCROLL]);
}

static void ptr_axis_source(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t s) {
	scroll_source = s;
}
static void ptr_axis_stop(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t t UNUSED, uint32_t a UNUSED) {
	scroll_stopped = true;
}
static void ptr_axis_direction(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t axis, uint32_t dir) {
	if (axis < 2)
		scroll_inverted[axis] =
			dir == WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED;
}
static void ptr_axis_discrete(void *d UNUSED, struct wl_pointer *p UNUSED,
		uint32_t a UNUSED, int32_t v UNUSED) {}

static const struct wl_pointer_listener pointer_listener = {
	.enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion,
	.button = ptr_button, .axis = ptr_axis, .frame = ptr_frame,
	.axis_source = ptr_axis_source, .axis_stop = ptr_axis_stop,
	.axis_discrete = ptr_axis_discrete, .axis_value120 = ptr_axis_value120,
	.axis_relative_direction = ptr_axis_direction,
};

static void relative_motion(void *d UNUSED,
		struct zwp_relative_pointer_v1 *r UNUSED, uint32_t hi UNUSED,
		uint32_t lo UNUSED, wl_fixed_t fdx, wl_fixed_t fdy,
		wl_fixed_t fux UNUSED, wl_fixed_t fuy UNUSED) {
	if (!captured) {
		double out = outward(wl_fixed_to_double(fdx), wl_fixed_to_double(fdy));
		if (!pointer_on_strip || laptop_buttons > 0)
			return;
		push = out < 0 ? 0 : push + out;
		if (push >= cfg.push && tab.ready && tablet_connected(&tab))
			capture();
		return;
	}
	if (!placed)
		return;
	/* The laptop's own acceleration, with Android's turned off, so the
	 * pointer feels the same on both screens. */
	scroll_end();
	double dx = wl_fixed_to_double(fdx), dy = wl_fixed_to_double(fdy);
	double px = travel();
	tablet_move(&tab, dx * px / cfg.entry_gain, dy * px / cfg.entry_gain);
	moved_since_query = true;

	double back = -outward(dx, dy);
	edge_dist = fmax(0, edge_dist - back * px);
	moved_after_query -= back * px;
	if (back < 0) {
		away_count++;
		at_edge = false;
		push = 0;
	} else if (at_edge && !tab.buttons) {
		push += back;
		if (push >= cfg.push)
			release("crossed back");
	}
}

static const struct zwp_relative_pointer_v1_listener relative_listener = {
	.relative_motion = relative_motion};

/* The tablet told us where its cursor really is. */
static void check_position(void) {
	if (!captured || !placed || tab.replies == replies_seen)
		return;
	replies_seen = tab.replies;
	if (!tab.pos.valid)
		return;
	const struct tablet_pos *p = &tab.pos;
	double dist = cfg.edge == EDGE_RIGHT ? p->x
		: cfg.edge == EDGE_LEFT          ? p->w - p->x
		: cfg.edge == EDGE_TOP           ? p->h - p->y
										 : p->y;
	edge_dist = fmax(0, dist + moved_after_query);
	if (away_count != away_at_query)
		return; /* already heading away from the edge again */
	switch (cfg.edge) {
	case EDGE_RIGHT: at_edge = p->x <= 2; break;
	case EDGE_LEFT: at_edge = p->x >= p->w - 3; break;
	case EDGE_TOP: at_edge = p->y >= p->h - 3; break;
	case EDGE_BOTTOM: at_edge = p->y <= 2; break;
	}
	if (!at_edge)
		push = 0;
}

/* ---- keyboard ----------------------------------------------------------- */

static void kb_keymap(void *d UNUSED, struct wl_keyboard *k UNUSED,
		uint32_t f UNUSED, int32_t fd, uint32_t s UNUSED) {
	close(fd);
}
static void kb_enter(void *d UNUSED, struct wl_keyboard *k UNUSED,
		uint32_t serial UNUSED, struct wl_surface *s UNUSED,
		struct wl_array *keys UNUSED) {
	/* keys already held belong to the laptop */
	have_keyboard = true;
	/* Only lock the pointer now: Mango drops an existing lock whenever the
	 * keyboard focus moves to a layer surface. */
	if (captured && !lock) {
		lock = zwp_pointer_constraints_v1_lock_pointer(constraints, strip,
				pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
		zwp_locked_pointer_v1_add_listener(lock, &lock_listener, NULL);
	}
}
static void kb_leave(void *d UNUSED, struct wl_keyboard *k UNUSED,
		uint32_t serial UNUSED, struct wl_surface *s UNUSED) {
	have_keyboard = false;
	if (captured)
		release("keyboard focus lost");
}

static void kb_key(void *d UNUSED, struct wl_keyboard *k UNUSED,
		uint32_t serial UNUSED, uint32_t t UNUSED, uint32_t key,
		uint32_t state) {
	if (!captured || state > WL_KEYBOARD_KEY_STATE_PRESSED)
		return;
	bool down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
	const uint8_t ctrl = 0x11, alt = 0x44;
	if (down && key == KEY_ESC && (mods & ctrl) && (mods & alt)) {
		release("hotkey");
		return;
	}
	uint16_t media = media_bit(key);
	if (media) {
		media_held = down ? media_held | media : media_held & ~media;
		tablet_media(&tab, media_held);
		return;
	}
	uint8_t usage = key < 256 ? hid_keys[key] : 0;
	if (!usage)
		return;
	if (usage >= 0xe0) {
		uint8_t bit = 1 << (usage - 0xe0);
		mods = down ? mods | bit : mods & ~bit;
	} else {
		int n = 0;
		for (int i = 0; i < 6; i++) /* drop it if present, close the gap */
			if (held[i] && held[i] != usage)
				held[n++] = held[i];
		memset(held + n, 0, 6 - n);
		if (down && n < 6)
			held[n] = usage;
	}
	tablet_keys(&tab, mods, held);
}

static void kb_modifiers(void *d UNUSED, struct wl_keyboard *k UNUSED,
		uint32_t s UNUSED, uint32_t a UNUSED, uint32_t b UNUSED,
		uint32_t c UNUSED, uint32_t g UNUSED) {}
static void kb_repeat(void *d UNUSED, struct wl_keyboard *k UNUSED,
		int32_t r UNUSED, int32_t y UNUSED) {}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = kb_keymap, .enter = kb_enter, .leave = kb_leave, .key = kb_key,
	.modifiers = kb_modifiers, .repeat_info = kb_repeat};

/* ---- touchpad gestures -------------------------------------------------- */

static void gesture_begin(uint32_t fingers) {
	scroll_end();
	gesture_x = gesture_y = 0;
	gesture_fingers = captured && placed ? (int)fingers : 0;
	if (gesture_fingers)
		tablet_fingers(&tab, gesture_fingers, 0, 0, 1);
}
static void gesture_move(wl_fixed_t dx, wl_fixed_t dy, double scale) {
	gesture_x += wl_fixed_to_double(dx);
	gesture_y += wl_fixed_to_double(dy);
	if (gesture_fingers)
		tablet_fingers(&tab, gesture_fingers, gesture_x, gesture_y, scale);
}
static void gesture_end(void) {
	gesture_fingers = 0;
	tablet_fingers_up(&tab);
}

static void sw_begin(void *d UNUSED, struct zwp_pointer_gesture_swipe_v1 *g UNUSED,
		uint32_t serial UNUSED, uint32_t t UNUSED, struct wl_surface *s UNUSED,
		uint32_t fingers) {
	gesture_begin(fingers);
}
static void sw_update(void *d UNUSED,
		struct zwp_pointer_gesture_swipe_v1 *g UNUSED, uint32_t t UNUSED,
		wl_fixed_t dx, wl_fixed_t dy) {
	gesture_move(cfg.flip_x ? -dx : dx, cfg.flip_y ? -dy : dy, 1);
}
static void sw_end(void *d UNUSED, struct zwp_pointer_gesture_swipe_v1 *g UNUSED,
		uint32_t serial UNUSED, uint32_t t UNUSED, int32_t cancelled UNUSED) {
	gesture_end();
}
static const struct zwp_pointer_gesture_swipe_v1_listener swipe_listener = {
	.begin = sw_begin, .update = sw_update, .end = sw_end};

static void pi_begin(void *d UNUSED, struct zwp_pointer_gesture_pinch_v1 *g UNUSED,
		uint32_t serial UNUSED, uint32_t t UNUSED, struct wl_surface *s UNUSED,
		uint32_t fingers) {
	gesture_begin(fingers);
}
static void pi_update(void *d UNUSED,
		struct zwp_pointer_gesture_pinch_v1 *g UNUSED, uint32_t t UNUSED,
		wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t scale, wl_fixed_t rot UNUSED) {
	gesture_move(dx, dy, wl_fixed_to_double(scale));
}
static void pi_end(void *d UNUSED, struct zwp_pointer_gesture_pinch_v1 *g UNUSED,
		uint32_t serial UNUSED, uint32_t t UNUSED, int32_t cancelled UNUSED) {
	gesture_end();
}
static const struct zwp_pointer_gesture_pinch_v1_listener pinch_listener = {
	.begin = pi_begin, .update = pi_update, .end = pi_end};

static void seat_caps(void *d UNUSED, struct wl_seat *s, uint32_t caps) {
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
		pointer = wl_seat_get_pointer(s);
		wl_pointer_add_listener(pointer, &pointer_listener, NULL);
		relative = zwp_relative_pointer_manager_v1_get_relative_pointer(
				relative_mgr, pointer);
		zwp_relative_pointer_v1_add_listener(relative, &relative_listener, NULL);
		if (gestures_mgr) {
			swipe = zwp_pointer_gestures_v1_get_swipe_gesture(gestures_mgr,
					pointer);
			zwp_pointer_gesture_swipe_v1_add_listener(swipe, &swipe_listener,
					NULL);
			pinch = zwp_pointer_gestures_v1_get_pinch_gesture(gestures_mgr,
					pointer);
			zwp_pointer_gesture_pinch_v1_add_listener(pinch, &pinch_listener,
					NULL);
		}
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && pointer) {
		release("mouse unplugged");
		zwp_relative_pointer_v1_destroy(relative);
		if (gestures_mgr) {
			zwp_pointer_gesture_swipe_v1_destroy(swipe);
			zwp_pointer_gesture_pinch_v1_destroy(pinch);
		}
		wl_pointer_release(pointer);
		pointer = NULL;
		pointer_on_strip = false;
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
		keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
	} else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) {
		wl_keyboard_release(keyboard);
		keyboard = NULL;
	}
}
static void seat_name(void *d UNUSED, struct wl_seat *s UNUSED,
		const char *n UNUSED) {}
static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_caps, .name = seat_name};

/* ---- outputs and the strip ---------------------------------------------- */

static void xo_position(void *d, struct zxdg_output_v1 *x UNUSED, int32_t px,
		int32_t py) {
	struct output *o = d;
	o->x = px;
	o->y = py;
	outputs_changed = true;
}
static void xo_size(void *d, struct zxdg_output_v1 *x UNUSED, int32_t w,
		int32_t h) {
	struct output *o = d;
	o->w = w;
	o->h = h;
	outputs_changed = true;
}
static void xo_done(void *d UNUSED, struct zxdg_output_v1 *x UNUSED) {}
static void xo_name(void *d, struct zxdg_output_v1 *x UNUSED, const char *n) {
	struct output *o = d;
	free(o->name);
	o->name = strdup(n);
	outputs_changed = true;
}
static void xo_desc(void *d UNUSED, struct zxdg_output_v1 *x UNUSED,
		const char *n UNUSED) {}
static const struct zxdg_output_v1_listener xdg_output_listener = {
	.logical_position = xo_position, .logical_size = xo_size, .done = xo_done,
	.name = xo_name, .description = xo_desc};

static void strip_remove(void) {
	release("screen layout changed");
	if (!strip)
		return;
	zwlr_layer_surface_v1_destroy(strip_layer);
	wl_surface_destroy(strip);
	strip = NULL;
	strip_layer = NULL;
	strip_output = NULL;
	pointer_on_strip = false;
}

static void strip_configure(void *d UNUSED, struct zwlr_layer_surface_v1 *l,
		uint32_t serial, uint32_t w, uint32_t h) {
	zwlr_layer_surface_v1_ack_configure(l, serial);
	if (!w || !h)
		return;
	strip_w = w;
	strip_h = h;
	int size = w * h * 4;
	int fd = memfd_create("flow-input-strip", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0) {
		logmsg("cannot allocate the edge strip: %s", strerror(errno));
		exit(1);
	}
	/* a fresh memfd is all zeroes, which is fully transparent */
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4,
			WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	wl_surface_attach(strip, buf, 0, 0);
	wl_surface_damage_buffer(strip, 0, 0, w, h);
	wl_surface_commit(strip);
	static struct wl_buffer *old;
	if (old)
		wl_buffer_destroy(old);
	old = buf;
}

static void strip_closed(void *d UNUSED,
		struct zwlr_layer_surface_v1 *l UNUSED) {
	strip_remove();
	outputs_changed = true;
}

static const struct zwlr_layer_surface_v1_listener strip_listener = {
	.configure = strip_configure, .closed = strip_closed};

static struct output *choose_output(void) {
	struct output *o, *best = NULL;
	int best_score = 0;
	wl_list_for_each(o, &outputs, link) {
		if (!o->w || !o->h)
			continue;
		if (cfg.output) {
			if (o->name && strcmp(o->name, cfg.output) == 0)
				return o;
			continue;
		}
		int score = cfg.edge == EDGE_RIGHT ? o->x + o->w
			: cfg.edge == EDGE_LEFT       ? -o->x
			: cfg.edge == EDGE_TOP        ? -o->y
										  : o->y + o->h;
		if (!best || score > best_score) {
			best = o;
			best_score = score;
		}
	}
	return best;
}

static void strip_update(void) {
	outputs_changed = false;
	struct output *o = choose_output();
	if (strip && o == strip_output)
		return;
	strip_remove();
	if (!o) {
		if (cfg.output)
			logmsg("waiting for monitor '%s'", cfg.output);
		return;
	}
	strip_output = o;
	strip = wl_compositor_create_surface(compositor);
	strip_layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, strip,
			o->wl, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "flow-input");
	const uint32_t T = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
		B = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
		L = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT,
		R = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
	const uint32_t anchors[] = {T | B | R, T | B | L, L | R | T, L | R | B};
	zwlr_layer_surface_v1_set_anchor(strip_layer, anchors[cfg.edge]);
	zwlr_layer_surface_v1_set_size(strip_layer, vertical_edge() ? 1 : 0,
			vertical_edge() ? 0 : 1);
	zwlr_layer_surface_v1_set_exclusive_zone(strip_layer, -1);
	zwlr_layer_surface_v1_add_listener(strip_layer, &strip_listener, NULL);
	wl_surface_commit(strip);
	logmsg("tablet is past the %s edge of %s", edge_names[cfg.edge],
			o->name ? o->name : "the screen");
}

static void watch_output(struct output *o) {
	if (!xdg_output_mgr || o->xdg)
		return;
	o->xdg = zxdg_output_manager_v1_get_xdg_output(xdg_output_mgr, o->wl);
	zxdg_output_v1_add_listener(o->xdg, &xdg_output_listener, o);
}

static uint32_t min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static void reg_global(void *d UNUSED, struct wl_registry *r, uint32_t id,
		const char *iface, uint32_t ver) {
#define IS(i) (strcmp(iface, i.name) == 0)
#define BIND(i, v) wl_registry_bind(r, id, &i, min_u32(ver, v))
	if (IS(wl_compositor_interface)) {
		compositor = BIND(wl_compositor_interface, 4);
	} else if (IS(wl_shm_interface)) {
		shm = BIND(wl_shm_interface, 1);
	} else if (IS(wl_seat_interface) && !seat) {
		seat = BIND(wl_seat_interface, 9);
	} else if (IS(zwlr_layer_shell_v1_interface)) {
		layer_shell = BIND(zwlr_layer_shell_v1_interface, 4);
	} else if (IS(zwp_pointer_constraints_v1_interface)) {
		constraints = BIND(zwp_pointer_constraints_v1_interface, 1);
	} else if (IS(zwp_relative_pointer_manager_v1_interface)) {
		relative_mgr = BIND(zwp_relative_pointer_manager_v1_interface, 1);
	} else if (IS(zwp_pointer_gestures_v1_interface)) {
		gestures_mgr = BIND(zwp_pointer_gestures_v1_interface, 1);
	} else if (IS(zwp_keyboard_shortcuts_inhibit_manager_v1_interface)) {
		shortcuts_mgr =
			BIND(zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
	} else if (IS(zwp_idle_inhibit_manager_v1_interface)) {
		idle_mgr = BIND(zwp_idle_inhibit_manager_v1_interface, 1);
	} else if (IS(zwlr_virtual_pointer_manager_v1_interface)) {
		vpointer_version = min_u32(ver, 2);
		vpointer_mgr = BIND(zwlr_virtual_pointer_manager_v1_interface, 2);
	} else if (IS(zxdg_output_manager_v1_interface)) {
		xdg_output_mgr = BIND(zxdg_output_manager_v1_interface, 3);
		struct output *o;
		wl_list_for_each(o, &outputs, link) watch_output(o);
	} else if (IS(wl_output_interface)) {
		struct output *o = calloc(1, sizeof(*o));
		o->id = id;
		o->wl = BIND(wl_output_interface, 2);
		wl_list_insert(&outputs, &o->link);
		watch_output(o);
	}
}

static void reg_remove(void *d UNUSED, struct wl_registry *r UNUSED,
		uint32_t id) {
	struct output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &outputs, link) {
		if (o->id != id)
			continue;
		if (o == strip_output)
			strip_remove();
		wl_list_remove(&o->link);
		if (o->xdg)
			zxdg_output_v1_destroy(o->xdg);
		wl_output_destroy(o->wl);
		free(o->name);
		free(o);
		outputs_changed = true;
	}
}
static const struct wl_registry_listener registry_listener = {
	.global = reg_global, .global_remove = reg_remove};

/* ---- periodic work ------------------------------------------------------ */

static void tick(void) {
	int64_t now = now_ms();
	if (!tablet_connected(&tab)) {
		if (captured)
			release("tablet gone");
		if (now >= tab.next_connect)
			tablet_connect(&tab);
		return;
	}
	/* an unanswered query is how we notice a dead Wi-Fi link */
	int64_t limit = captured ? 2500 : 8000;
	if (tab.query_busy && now - tab.query_sent > limit) {
		release("tablet not responding");
		tablet_disconnect(&tab, "not responding");
		return;
	}
	if (!captured) {
		if (!tab.query_busy && now - tab.query_sent > 30000)
			tablet_query(&tab);
		if (tab.created && cfg.detach_after &&
				now - released_at > cfg.detach_after * 1000LL)
			tablet_destroy(&tab);
		return;
	}
	if ((!locked || !have_keyboard) && now - captured_at > 1000) {
		release("compositor did not hand over the input");
		return;
	}
	/* Android needs a moment to start using a new input device */
	if (!placed && locked && now - tab.created_at >= 700) {
		tablet_place(&tab, cfg.edge, entry_frac, cfg.entry_gain);
		placed = true;
		at_edge = true;
		edge_dist = moved_after_query = 0;
		moved_since_query = true;
		tab.query_sent = now; /* let the placement land before asking */
	}
	if (placed && !tab.query_busy) {
		int64_t age = now - tab.query_sent;
		/* Asking briefly blocks input handling on the tablet, so only do it
		 * often when the cursor may be about to reach the way back. */
		if ((moved_since_query && edge_dist < 500 && age >= 40) || age >= 1000) {
			moved_after_query = 0;
			away_at_query = away_count;
			moved_since_query = false;
			tablet_query(&tab);
		}
	}
	if (placed)
		tablet_flush_motion(&tab);
	tablet_keepalive(&tab);
}

/* Drives the tablet without touching the laptop's input. */
static int selftest(void) {
	int64_t end = now_ms() + 10000;
	while (!tab.ready && now_ms() < end) {
		if (!tablet_connected(&tab) && now_ms() >= tab.next_connect)
			tablet_connect(&tab);
		tablet_pump(&tab);
		usleep(5000);
	}
	if (!tab.ready) {
		logmsg("selftest: no tablet answered; check 'adb devices'");
		return 1;
	}
	tablet_create(&tab);
	usleep(900000);
	int bad = 0;
	const double fracs[] = {0.25, 0.75, 0.5};
	for (int i = 0; i < 3; i++) {
		tablet_place(&tab, cfg.edge, fracs[i], cfg.entry_gain);
		for (int k = 0; k < 130; k++) {
			tablet_pump(&tab);
			usleep(5000);
		}
		unsigned before = tab.replies;
		int64_t t0 = now_ms();
		tablet_query(&tab);
		while (tab.replies == before && now_ms() - t0 < 3000 &&
				tablet_connected(&tab)) {
			tablet_pump(&tab);
			usleep(1000);
		}
		if (tab.replies == before || !tab.pos.valid) {
			logmsg("selftest: could not read the cursor position");
			bad = 1;
			break;
		}
		double got = vertical_edge() ? tab.pos.y / tab.pos.h
									 : tab.pos.x / tab.pos.w;
		bool ok = fabs(got - fracs[i]) < 0.05;
		logmsg("selftest: wanted %.0f%% along the edge, cursor at (%.0f, %.0f) "
			   "= %.0f%%, answered in %lld ms: %s", fracs[i] * 100, tab.pos.x,
				tab.pos.y, got * 100, (long long)(now_ms() - t0),
				ok ? "ok" : "off, adjust entry-gain");
		bad |= !ok;
	}
	tablet_disconnect(&tab, NULL);
	return bad;
}

/* ---- options ------------------------------------------------------------ */

static const char usage_text[] =
	"Usage: flow-input [options]\n\n"
	"Push the pointer through a screen edge to control an Android tablet.\n"
	"Push back through the same side, or press Ctrl+Alt+Escape, to return.\n\n"
	"  --edge SIDE         where the tablet sits: right (default), left, top, "
	"bottom\n"
	"  --output NAME       monitor to use (default: the outermost on that side)\n"
	"  --serial SERIAL     adb device to use (default: the only real one)\n"
	"  --tablet-id ID      find this tablet on Wi-Fi by itself; the ID is\n"
	"                      'adb shell getprop ro.serialno'\n"
	"  --speed N           pointer speed on the tablet (default 1.0)\n"
	"  --push N            how hard to push to cross an edge (default 40)\n"
	"  --entry-gain N      tablet pixels per mouse count (default 2.72)\n"
	"  --detach-after SEC  unplug the virtual keyboard when idle, so the\n"
	"                      on-screen one returns (default 60, 0 = never)\n"
	"  --natural-scroll yes|no\n"
	"                      touchpad: content follows the fingers (default no)\n"
	"  --flip-swipes no|horizontal|vertical|both\n"
	"                      reverse 3+ finger swipes (default no)\n"
	"  --config FILE       default: ~/.config/flow-input/config\n"
	"  --selftest          check the tablet link, then exit\n"
	"  --verbose           log every crossing\n"
	"  --help\n\n"
	"The config file takes the same names, one per line: edge = left\n";

static bool number(const char *s, double lo, double hi, double *out) {
	char *end;
	double v = strtod(s, &end);
	if (end == s || *end || !(v >= lo && v <= hi))
		return false;
	*out = v;
	return true;
}

static bool set_option(const char *key, const char *val) {
	double v;
	if (!strcmp(key, "edge")) {
		for (int i = 0; i < 4; i++)
			if (!strcmp(val, edge_names[i])) {
				cfg.edge = i;
				return true;
			}
	} else if (!strcmp(key, "output")) {
		cfg.output = strdup(val);
		return true;
	} else if (!strcmp(key, "serial")) {
		tab.want_serial = strdup(val);
		return true;
	} else if (!strcmp(key, "tablet-id")) {
		if (!*val || val[strspn(val, "0123456789abcdefghijklmnopqrstuvwxyz"
					"ABCDEFGHIJKLMNOPQRSTUVWXYZ")])
			return false;
		tab.want_id = strdup(val);
		return true;
	} else if (!strcmp(key, "speed") && number(val, 0.05, 20, &v)) {
		cfg.speed = v;
		return true;
	} else if (!strcmp(key, "push") && number(val, 0, 5000, &v)) {
		cfg.push = v;
		return true;
	} else if (!strcmp(key, "entry-gain") && number(val, 0.05, 50, &v)) {
		cfg.entry_gain = v;
		return true;
	} else if (!strcmp(key, "detach-after") && number(val, 0, 86400, &v)) {
		cfg.detach_after = (int)v;
		return true;
	}
	else if (!strcmp(key, "natural-scroll") &&
			(!strcmp(val, "yes") || !strcmp(val, "no"))) {
		cfg.natural_scroll = !strcmp(val, "yes");
		return true;
	}
	else if (!strcmp(key, "flip-swipes")) {
		bool both = !strcmp(val, "both"), x = !strcmp(val, "horizontal"),
			 y = !strcmp(val, "vertical");
		if (both || x || y || !strcmp(val, "no")) {
			cfg.flip_x = both || x;
			cfg.flip_y = both || y;
			return true;
		}
	}
	return false;
}

static void load_config(const char *path, bool must_exist) {
	FILE *f = fopen(path, "r");
	if (!f) {
		if (must_exist) {
			logmsg("cannot read %s: %s", path, strerror(errno));
			exit(2);
		}
		return;
	}
	char line[512];
	for (int n = 1; fgets(line, sizeof(line), f); n++) {
		line[strcspn(line, "#\n")] = 0;
		char key[64], val[256], extra;
		int got = sscanf(line, " %63[a-z-] = %255s %c", key, val, &extra);
		if (got == 2 && set_option(key, val))
			continue;
		if (line[strspn(line, " \t\r")]) {
			logmsg("%s:%d: not understood: %s", path, n, line);
			exit(2);
		}
	}
	fclose(f);
}

int main(int argc, char **argv) {
	static const struct option opts[] = {
		{"edge", 1, 0, 'o'}, {"output", 1, 0, 'o'}, {"serial", 1, 0, 'o'},
		{"tablet-id", 1, 0, 'o'},
		{"speed", 1, 0, 'o'}, {"push", 1, 0, 'o'}, {"entry-gain", 1, 0, 'o'},
		{"detach-after", 1, 0, 'o'}, {"natural-scroll", 1, 0, 'o'},
		{"flip-swipes", 1, 0, 'o'}, {"config", 1, 0, 'c'},
		{"selftest", 0, 0, 't'}, {"verbose", 0, 0, 'v'}, {"help", 0, 0, 'h'},
		{0}};
	const char *config = NULL;
	bool test = false;
	int c, idx = 0;
	/* first pass finds --config, second lets flags override the file */
	while ((c = getopt_long(argc, argv, "vh", opts, &idx)) != -1) {
		if (c == 'c')
			config = optarg;
		if (c == 'h') {
			fputs(usage_text, stdout);
			return 0;
		}
		if (c == '?')
			return 2;
	}
	if (optind < argc) {
		logmsg("unexpected argument: %s", argv[optind]);
		return 2;
	}
	if (config) {
		load_config(config, true);
	} else {
		char path[4096];
		const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
		if (x && *x)
			snprintf(path, sizeof(path), "%s/flow-input/config", x);
		else
			snprintf(path, sizeof(path), "%s/.config/flow-input/config",
					h ? h : "");
		load_config(path, false);
	}
	optind = 1;
	while ((c = getopt_long(argc, argv, "vh", opts, &idx)) != -1) {
		if (c == 't')
			test = true;
		if (c == 'v')
			tab.verbose = true;
		if (c == 'o' && !set_option(opts[idx].name, optarg)) {
			logmsg("bad value for --%s: %s", opts[idx].name, optarg);
			return 2;
		}
	}

	signal(SIGPIPE, SIG_IGN);
	tablet_init(&tab);
	if (test)
		return selftest();

	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGHUP);
	sigprocmask(SIG_BLOCK, &set, NULL);
	int sfd = signalfd(-1, &set, SFD_CLOEXEC);

	wl_list_init(&outputs);
	display = wl_display_connect(NULL);
	if (!display) {
		logmsg("cannot connect to Wayland; run this inside your session");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!compositor || !shm || !seat || !layer_shell || !constraints ||
			!relative_mgr || !xdg_output_mgr ||
			wl_seat_get_version(seat) < 5) {
		logmsg("this compositor lacks a protocol flow-input needs");
		return 1;
	}
	if (!shortcuts_mgr)
		logmsg("compositor shortcuts cannot be forwarded to the tablet");
	wl_seat_add_listener(seat, &seat_listener, NULL);
	wl_display_roundtrip(display);

	while (running) {
		if (outputs_changed)
			strip_update();
		tick();
		while (wl_display_prepare_read(display) != 0)
			wl_display_dispatch_pending(display);
		wl_display_flush(display);

		bool moving = captured && (fabs(tab.mx) >= 1 || fabs(tab.my) >= 1 ||
				fabs(tab.wx) >= 1 || fabs(tab.wy) >= 1);
		struct pollfd fds[] = {
			{wl_display_get_fd(display), POLLIN, 0},
			{sfd, POLLIN, 0},
			{tab.query_out, POLLIN, 0},
			{tab.queue_len ? tab.hid_fd : -1, POLLOUT, 0},
		};
		int r = poll(fds, 4, moving ? 4 : captured ? 20 : 500);
		if (r < 0 && errno != EINTR) {
			wl_display_cancel_read(display);
			break;
		}
		if (r > 0 && (fds[0].revents & POLLIN))
			wl_display_read_events(display);
		else
			wl_display_cancel_read(display);
		if (r > 0 && (fds[1].revents & POLLIN))
			running = false;
		if (wl_display_dispatch_pending(display) < 0 ||
				(r > 0 && (fds[0].revents & (POLLHUP | POLLERR)))) {
			logmsg("lost the Wayland connection");
			tablet_disconnect(&tab, NULL);
			return 1;
		}
		tablet_pump(&tab);
		check_position();
	}
	release("quitting");
	wl_display_roundtrip(display);
	tablet_disconnect(&tab, NULL);
	wl_display_disconnect(display);
	return 0;
}

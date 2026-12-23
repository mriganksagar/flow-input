/* Tablet side: a virtual mouse + keyboard on Android, driven over adb. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum edge { EDGE_RIGHT, EDGE_LEFT, EDGE_TOP, EDGE_BOTTOM };

struct tablet_pos {
	bool valid;
	double x, y; /* logical pixels, as the tablet is currently rotated */
	int w, h;    /* logical screen size, 0 if not known yet */
};

struct tablet {
	const char *want_serial; /* NULL = pick automatically */
	const char *want_id;     /* hardware serial; also found over Wi-Fi */
	bool verbose;

	char serial[128];
	char found_addr[128]; /* where want_id was last seen on the network */
	int find_pid, find_fd;
	int64_t next_find;
	int hid_pid, query_pid;
	int hid_fd, query_in, query_out;
	int pad_pid, pad_fd; /* virtual touchpad, used only for gestures */
	int pad_fingers;     /* fingers currently on it */
	bool ready;   /* tablet has answered at least one query */
	bool created; /* the virtual device currently exists */
	bool fresh;   /* ... and its cursor has not moved yet */
	int64_t created_at, next_connect;

	uint8_t queue[64 * 1024];
	int queue_len;

	/* motion waits here while the link is busy, so lag never piles up */
	double mx, my, wx, wy;
	uint8_t buttons, sent_buttons;
	int64_t last_motion;

	bool query_busy;
	int64_t query_sent, reply_at;
	unsigned replies;
	char line[512];
	int line_len;
	int64_t newest_event;
	int orientation;
	double raw_x, raw_y;
	bool have_raw;
	struct tablet_pos pos;
};

int64_t now_ms(void);
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void tablet_init(struct tablet *t);
void tablet_connect(struct tablet *t);
void tablet_disconnect(struct tablet *t, const char *why);
bool tablet_connected(const struct tablet *t);
/* Call after poll(): moves bytes, parses replies, notices dead children. */
void tablet_pump(struct tablet *t);
/* Ask for the real cursor position; the answer arrives via tablet_pump(). */
void tablet_query(struct tablet *t);

void tablet_create(struct tablet *t);
void tablet_destroy(struct tablet *t);
void tablet_move(struct tablet *t, double dx, double dy);
void tablet_scroll(struct tablet *t, double right, double down);
void tablet_button(struct tablet *t, int bit, bool down);
void tablet_flush_motion(struct tablet *t);
void tablet_keys(struct tablet *t, uint8_t mods, const uint8_t keys[6]);
void tablet_media(struct tablet *t, uint16_t bits);
/* Keeps the tablet's Wi-Fi radio awake; it dozes after a few idle ms. */
void tablet_keepalive(struct tablet *t);
/* Gestures: dx/dy are distances since the start, in pointer units. */
void tablet_fingers(struct tablet *t, int count, double dx, double dy,
		double scale);
void tablet_fingers_up(struct tablet *t);
void tablet_release_all(struct tablet *t);
/* Put the cursor on the side facing the laptop, frac (0..1) along it. The
 * position along the side is left alone if the tablet mouse just moved. */
void tablet_place(struct tablet *t, enum edge e, double frac, double gain);

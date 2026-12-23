#define _GNU_SOURCE
#include "tablet.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/uhid.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The kernel takes exactly one uhid event per write() and zero-fills short
 * ones, so every event is padded to one fixed size and dd on the tablet
 * regroups the byte stream into writes of that size. */
#define BLOCK 512
#define HID_CMD "exec dd ibs=512 obs=512 of=/dev/uhid status=none"

/* Input lines: "+" turns Android's pointer acceleration off, "-" puts the
 * user's setting back (also done when the link closes), and "q" asks for the
 * cursor. Replies: V = screen, M = recent mouse events, E = end. */
#define ACCEL "system mouse_pointer_acceleration_enabled"
/* The original value lives on the tablet, so that a reboot or a second copy of
 * flow-input cannot make us mistake our own 0 for the user's choice. */
#define ACCEL_FILE "/data/local/tmp/flow-input.accel"
#define QUERY_CMD \
	"f=" ACCEL_FILE "; back() { [ -s $f ] || return; old=$(cat $f); " \
	"case $old in null) settings delete " ACCEL ";; " \
	"*) settings put " ACCEL " $old;; esac >/dev/null 2>&1; rm -f $f; }; " \
	"trap back EXIT; trap 'exit 0' HUP TERM INT; " \
	"while read -r x; do case $x in " \
	"+) [ -s $f ] || settings get " ACCEL " >$f; " \
	"settings put " ACCEL " 0;; -) back;; " \
	"*) dumpsys input 2>/dev/null | sed -nE " \
	"-e 's/.*Viewport INTERNAL: displayId=0,.*orientation=([0-9]),.*" \
	"logicalFrame=\\[[-0-9]+, [-0-9]+, ([0-9]+), ([0-9]+)\\].*/V \\1 \\2 \\3/p' " \
	"-e 's/.*eventTime=([0-9]+)ns, source=MOUSE, displayId=0,.*" \
	"pointers=\\[0: \\(([-0-9.]+), ([-0-9.]+)\\).*/M \\1 \\2 \\3/p'; " \
	"echo E;; esac; done"

/* Android only does gestures for real touchpads. This one is 300 x 300 mm, so
 * that the fingers never run out of room during a long scroll. */
#define PAD_W 9000
#define PAD_H 9000
#define PAD_CMD "exec uinput - >/dev/null 2>&1"
#define AXIS(code, max, res) \
	"{\"code\":" #code ",\"info\":{\"value\":0,\"minimum\":0,\"maximum\":" #max \
	",\"fuzz\":0,\"flat\":0,\"resolution\":" #res "}}"
static const char pad_register[] =
	"{\"id\":1,\"command\":\"register\",\"name\":\"flow-input Touchpad\","
	"\"vid\":4617,\"pid\":61711,\"bus\":\"usb\",\"configuration\":["
	"{\"type\":100,\"data\":[1,3]},"                         /* EV_KEY, EV_ABS */
	"{\"type\":101,\"data\":[272,325,330,333,334,335,328]}," /* buttons, tools */
	"{\"type\":103,\"data\":[0,1,47,53,54,57]},"             /* axes */
	"{\"type\":110,\"data\":[0,2]}],"                        /* pointer, buttonpad */
	"\"abs_info\":[" AXIS(0, 9000, 30) "," AXIS(1, 9000, 30) ","
	AXIS(47, 4, 0) "," AXIS(53, 9000, 30) "," AXIS(54, 9000, 30) ","
	AXIS(57, 65535, 0) "]}\n";

enum { REPORT_MOUSE = 1, REPORT_KEYS = 2, REPORT_MEDIA = 3 };

static const uint8_t descriptor[] = {
	/* mouse: 5 buttons, 16-bit x/y, wheel, horizontal wheel */
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, REPORT_MOUSE,
	0x09, 0x01, 0xa1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01,
	0x95, 0x05, 0x75, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31,
	0x16, 0x01, 0x80, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
	0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0x05, 0x0c, 0x0a, 0x38, 0x02, 0x95, 0x01, 0x81, 0x06,
	0xc0, 0xc0,
	/* keyboard: 8 modifiers, 6 keys */
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, REPORT_KEYS,
	0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
	0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
	0x19, 0x00, 0x2a, 0xff, 0x00, 0x15, 0x00, 0x26, 0xff, 0x00,
	0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
	0xc0,
	/* media keys: one bit each, in the order of media_bit() in keymap.h.
	 * Declaring a whole usage range makes Android think it is a joystick. */
	0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, REPORT_MEDIA,
	0x15, 0x00, 0x25, 0x01,
	0x09, 0xe2, 0x09, 0xe9, 0x09, 0xea, 0x09, 0xcd, 0x09, 0xb5, 0x09, 0xb6,
	0x09, 0xb7, 0x09, 0x6f, 0x09, 0x70,
	0x75, 0x01, 0x95, 0x09, 0x81, 0x02,
	0x95, 0x07, 0x81, 0x01,
	0xc0,
};
_Static_assert(offsetof(struct uhid_event, u.create2.rd_data) +
		sizeof(descriptor) <= BLOCK, "descriptor must fit in one block");

int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

void logmsg(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fputs("flow-input: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static void close_fd(int *fd) {
	if (*fd >= 0)
		close(*fd);
	*fd = -1;
}

/* ---- processes ---------------------------------------------------------- */

static int spawn(char *const argv[], int *in, int *out) {
	int pin[2] = {-1, -1}, pout[2] = {-1, -1};
	if (pipe2(pin, O_CLOEXEC) < 0)
		return -1;
	if (out && pipe2(pout, O_CLOEXEC) < 0) {
		close(pin[0]);
		close(pin[1]);
		return -1;
	}
	pid_t parent = getpid();
	pid_t pid = fork();
	if (pid == 0) {
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGPIPE, SIG_DFL);
		if (in) {
			/* long-lived helpers must not outlive us */
			prctl(PR_SET_PDEATHSIG, SIGTERM);
			if (getppid() != parent)
				_exit(1);
		}
		dup2(pin[0], 0);
		if (out)
			dup2(pout[1], 1);
		execvp(argv[0], argv);
		fprintf(stderr, "flow-input: cannot run %s: %s\n", argv[0],
				strerror(errno));
		_exit(127);
	}
	close(pin[0]);
	if (out)
		close(pout[1]);
	if (pid < 0) {
		close(pin[1]);
		if (out)
			close(pout[0]);
		return -1;
	}
	if (in)
		*in = pin[1];
	else
		close(pin[1]);
	if (out)
		*out = pout[0];
	return pid;
}

/* Emulators are skipped. If one tablet is attached over both USB and Wi-Fi,
 * USB wins. Two different devices are ambiguous: the user must choose. */
static bool is_wanted(const struct tablet *t, const char *serial) {
	if (t->want_serial)
		return strcmp(serial, t->want_serial) == 0;
	return strcmp(serial, t->want_id) == 0 ||
		(t->found_addr[0] && strcmp(serial, t->found_addr) == 0);
}

/* Wireless debugging gets a new port every time, so ask the network where the
 * tablet is. Runs in the background; prints the address it connected to. */
static const char find_script[] =
	"avahi-browse -rpt _adb-tls-connect._tcp 2>/dev/null | "
	"while IFS=';' read -r k _ proto _ _ _ _ ip port txt; do "
	"[ \"$k$proto\" = '=IPv4' ] || continue; "
	"case $txt in *\"\\\"serial=$1\\\"\"*) ;; *) continue;; esac; "
	"adb devices | grep -q \"^$ip:$port[[:space:]]*offline\" && "
	"adb disconnect \"$ip:$port\" >/dev/null; "
	"adb connect \"$ip:$port\" >/dev/null 2>&1; echo \"$ip:$port\"; break; done";

static void find_poll(struct tablet *t) {
	if (t->find_pid > 0 && waitpid(t->find_pid, NULL, WNOHANG) == t->find_pid) {
		char buf[sizeof(t->found_addr)] = "";
		ssize_t n = read(t->find_fd, buf, sizeof(buf) - 1);
		close_fd(&t->find_fd);
		t->find_pid = -1;
		if (n > 0) {
			buf[strcspn(buf, "\n")] = 0;
			strcpy(t->found_addr, buf);
			logmsg("found the tablet at %s", buf);
		}
	}
}

static void find_start(struct tablet *t) {
	if (!t->want_id || t->find_pid > 0 || now_ms() < t->next_find)
		return;
	char *argv[] = {"sh", "-c", (char *)find_script, "find",
		(char *)t->want_id, NULL};
	t->next_find = now_ms() + 10000;
	t->find_pid = spawn(argv, NULL, &t->find_fd);
}

static bool pick_device(struct tablet *t) {
	char *argv[] = {"adb", "devices", "-l", NULL};
	int out;
	int pid = spawn(argv, NULL, &out);
	if (pid < 0)
		return false;
	FILE *f = fdopen(out, "r");
	char line[512], model[128] = "";
	bool found = false, found_usb = false, ambiguous = false;
	while (f && fgets(line, sizeof(line), f)) {
		char serial[128], state[32];
		if (sscanf(line, "%127s %31s", serial, state) != 2 ||
				strcmp(state, "device") != 0)
			continue;
		if (t->want_serial || t->want_id) {
			if (is_wanted(t, serial)) {
				strcpy(t->serial, serial);
				found = true;
			}
			continue;
		}
		if (strncmp(serial, "emulator-", 9) == 0)
			continue;
		char m[128] = "?";
		char *p = strstr(line, "model:");
		if (p)
			sscanf(p, "model:%127s", m);
		bool usb = !strchr(serial, ':') && !strstr(serial, "._tcp");
		if (found && strcmp(m, model) != 0)
			ambiguous = true;
		if (!found || (usb && !found_usb)) {
			strcpy(t->serial, serial);
			strcpy(model, m);
			found_usb = usb;
		}
		found = true;
	}
	if (f)
		fclose(f);
	waitpid(pid, NULL, 0);
	if (ambiguous) {
		static bool told;
		if (!told)
			logmsg("several Android devices are attached; choose one with "
				   "--serial (see 'adb devices')");
		told = true;
		return false;
	}
	return found;
}

void tablet_init(struct tablet *t) {
	t->find_pid = t->find_fd = -1;
	t->hid_pid = t->query_pid = t->pad_pid = -1;
	t->pad_fd = t->hid_fd = t->query_in = t->query_out = -1;
}

bool tablet_connected(const struct tablet *t) { return t->hid_fd >= 0; }

static void reap(int *pid) {
	if (*pid > 0) {
		kill(*pid, SIGTERM);
		waitpid(*pid, NULL, 0);
	}
	*pid = -1;
}

static void pad_close(struct tablet *t) {
	close_fd(&t->pad_fd);
	reap(&t->pad_pid);
	t->pad_fingers = 0;
}

/* Closing the link makes dd exit, and the kernel then removes the virtual
 * device, so nothing can stay stuck down on the tablet. */
void tablet_disconnect(struct tablet *t, const char *why) {
	if (tablet_connected(t) && why)
		logmsg("tablet disconnected: %s", why);
	pad_close(t);
	close_fd(&t->hid_fd);
	if (!why && t->created && t->query_in >= 0) {
		/* Normal exit: let the tablet restore its setting before adb goes
		 * away. On a broken link the tablet's own trap does it. */
		if (write(t->query_in, "-\nq\n", 4) == 4) {
			struct pollfd p = {t->query_out, POLLIN, 0};
			poll(&p, 1, 1000);
		}
	}
	close_fd(&t->query_in);
	close_fd(&t->query_out);
	reap(&t->hid_pid);
	reap(&t->query_pid);
	t->ready = t->created = t->query_busy = t->have_raw = false;
	t->queue_len = t->line_len = 0;
	t->newest_event = 0;
	t->mx = t->my = t->wx = t->wy = 0;
	t->buttons = t->sent_buttons = 0;
	t->pos = (struct tablet_pos){0};
	t->next_connect = now_ms() + 3000;
}

void tablet_connect(struct tablet *t) {
	t->next_connect = now_ms() + 3000;
	find_poll(t);
	if (!pick_device(t)) {
		find_start(t);
		return;
	}
	char *hid[] = {"adb", "-s", t->serial, "shell", "-T", HID_CMD, NULL};
	char *query[] = {"adb", "-s", t->serial, "shell", "-T", QUERY_CMD, NULL};
	t->hid_pid = spawn(hid, &t->hid_fd, NULL);
	t->query_pid = spawn(query, &t->query_in, &t->query_out);
	if (t->hid_pid < 0 || t->query_pid < 0) {
		tablet_disconnect(t, "could not start adb");
		return;
	}
	/* a small pipe keeps old motion from queueing up behind a slow link */
	fcntl(t->hid_fd, F_SETPIPE_SZ, 4096);
	fcntl(t->hid_fd, F_SETFL, O_NONBLOCK);
	fcntl(t->query_in, F_SETFL, O_NONBLOCK);
	fcntl(t->query_out, F_SETFL, O_NONBLOCK);
	tablet_query(t);
}

/* ---- cursor position ---------------------------------------------------- */

void tablet_query(struct tablet *t) {
	if (t->query_busy || t->query_in < 0)
		return;
	if (write(t->query_in, "q\n", 2) == 2) {
		t->query_busy = true;
		t->query_sent = now_ms();
	}
}

/* Android reports the cursor in the panel's unrotated coordinates. */
static void update_pos(struct tablet *t) {
	struct tablet_pos *p = &t->pos;
	p->valid = t->have_raw && p->w > 0;
	if (!p->valid)
		return;
	double x = t->raw_x, y = t->raw_y;
	switch (t->orientation) {
	case 1: p->x = y; p->y = p->h - x; break;
	case 2: p->x = p->w - x; p->y = p->h - y; break;
	case 3: p->x = p->w - y; p->y = x; break;
	default: p->x = x; p->y = y; break;
	}
}

static void handle_line(struct tablet *t, const char *line) {
	long long when;
	double x, y;
	int o, w, h;
	if (sscanf(line, "V %d %d %d", &o, &w, &h) == 3) {
		t->orientation = o;
		t->pos.w = w;
		t->pos.h = h;
	} else if (sscanf(line, "M %lld %lf %lf", &when, &x, &y) == 3) {
		if (when >= t->newest_event) {
			t->newest_event = when;
			t->raw_x = x;
			t->raw_y = y;
			t->have_raw = true;
		}
	} else if (line[0] == 'E') {
		update_pos(t);
		t->query_busy = false;
		t->reply_at = now_ms();
		t->replies++;
		if (!t->ready)
			logmsg("tablet ready (%dx%d)", t->pos.w, t->pos.h);
		t->ready = true;
	}
}

static bool write_queue(struct tablet *t) {
	while (t->queue_len > 0) {
		ssize_t n = write(t->hid_fd, t->queue, t->queue_len);
		if (n < 0)
			return errno == EAGAIN || errno == EINTR;
		memmove(t->queue, t->queue + n, t->queue_len - n);
		t->queue_len -= n;
	}
	return true;
}

void tablet_pump(struct tablet *t) {
	if (!tablet_connected(t))
		return;
	char buf[4096];
	ssize_t n;
	while ((n = read(t->query_out, buf, sizeof(buf))) > 0) {
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] == '\n') {
				t->line[t->line_len] = 0;
				t->line_len = 0;
				handle_line(t, t->line);
			} else if (t->line_len < (int)sizeof(t->line) - 1) {
				t->line[t->line_len++] = buf[i];
			}
		}
	}
	if (n == 0) {
		tablet_disconnect(t, "adb connection closed");
		return;
	}
	if (waitpid(t->hid_pid, NULL, WNOHANG) == t->hid_pid) {
		t->hid_pid = -1;
		tablet_disconnect(t, "input channel closed");
		return;
	}
	if (!write_queue(t))
		tablet_disconnect(t, "input channel broke");
}

/* ---- HID ---------------------------------------------------------------- */

static void enqueue(struct tablet *t, const struct uhid_event *ev) {
	if (!tablet_connected(t))
		return;
	if (t->queue_len + BLOCK > (int)sizeof(t->queue)) {
		tablet_disconnect(t, "link stalled");
		return;
	}
	memcpy(t->queue + t->queue_len, ev, BLOCK);
	t->queue_len += BLOCK;
	if (!write_queue(t))
		tablet_disconnect(t, "input channel broke");
}

static void report(struct tablet *t, const uint8_t *data, int len) {
	if (!t->created)
		return;
	struct uhid_event ev = {.type = UHID_INPUT2};
	ev.u.input2.size = len;
	memcpy(ev.u.input2.data, data, len);
	enqueue(t, &ev);
}

void tablet_create(struct tablet *t) {
	if (t->created || !tablet_connected(t))
		return;
	struct uhid_event ev = {.type = UHID_CREATE2};
	strcpy((char *)ev.u.create2.name, "flow-input");
	ev.u.create2.rd_size = sizeof(descriptor);
	ev.u.create2.bus = 0x03; /* USB */
	ev.u.create2.vendor = 0x1209;
	ev.u.create2.product = 0xf10e;
	ev.u.create2.version = 1;
	memcpy(ev.u.create2.rd_data, descriptor, sizeof(descriptor));
	t->created = t->fresh = true;
	t->last_motion = 0;
	t->created_at = now_ms();
	enqueue(t, &ev);
	if (!t->created)
		return;
	if (write(t->query_in, "+\n", 2) != 2)
		logmsg("could not turn off the tablet's pointer acceleration");
	char *pad[] = {"adb", "-s", t->serial, "shell", "-T", PAD_CMD, NULL};
	t->pad_pid = spawn(pad, &t->pad_fd, NULL);
	if (t->pad_pid < 0)
		return;
	fcntl(t->pad_fd, F_SETFL, O_NONBLOCK);
	if (write(t->pad_fd, pad_register, sizeof(pad_register) - 1) < 0)
		pad_close(t);
}

void tablet_destroy(struct tablet *t) {
	if (!t->created)
		return;
	struct uhid_event ev = {.type = UHID_DESTROY};
	t->created = false;
	pad_close(t);
	if (write(t->query_in, "-\n", 2) != 2)
		logmsg("could not restore the tablet's pointer acceleration");
	enqueue(t, &ev);
}

static void send_mouse(struct tablet *t, int x, int y, int wheel, int pan) {
	uint8_t r[] = {REPORT_MOUSE, t->buttons, x & 0xff, (x >> 8) & 0xff,
		y & 0xff, (y >> 8) & 0xff, (uint8_t)wheel, (uint8_t)pan};
	t->sent_buttons = t->buttons;
	t->last_motion = now_ms();
	report(t, r, sizeof(r));
}

/* Removes and returns the whole part, keeping the fraction for next time. */
static int take(double *v, int limit) {
	double whole = trunc(*v);
	whole = fmax(-limit, fmin(limit, whole));
	*v -= whole;
	return (int)whole;
}

static void flush_now(struct tablet *t) {
	int x = take(&t->mx, 32767), y = take(&t->my, 32767);
	int wheel = take(&t->wy, 127), pan = take(&t->wx, 127);
	if (x || y || wheel || pan || t->buttons != t->sent_buttons)
		send_mouse(t, x, y, wheel, pan);
}

void tablet_flush_motion(struct tablet *t) {
	if (t->created && t->queue_len == 0 && now_ms() - t->last_motion >= 4)
		flush_now(t);
}

void tablet_move(struct tablet *t, double dx, double dy) {
	t->mx += dx;
	t->my += dy;
}

void tablet_scroll(struct tablet *t, double right, double down) {
	t->wx += right;
	t->wy -= down;
}

void tablet_button(struct tablet *t, int bit, bool down) {
	flush_now(t); /* click where the cursor is, not where it was */
	if (down)
		t->buttons |= 1 << bit;
	else
		t->buttons &= ~(1 << bit);
	flush_now(t);
}

void tablet_keys(struct tablet *t, uint8_t mods, const uint8_t keys[6]) {
	flush_now(t);
	uint8_t r[8] = {REPORT_KEYS, mods};
	memcpy(r + 2, keys, 6);
	report(t, r, sizeof(r));
}

void tablet_media(struct tablet *t, uint16_t bits) {
	uint8_t r[] = {REPORT_MEDIA, bits & 0xff, bits >> 8};
	report(t, r, sizeof(r));
}

void tablet_keepalive(struct tablet *t) {
	/* an unchanged report: Android sees no event at all */
	if (t->created && t->queue_len == 0 && now_ms() - t->last_motion >= 15)
		send_mouse(t, 0, 0, 0, 0);
}

static void pad_send(struct tablet *t, const char *events, int len) {
	char out[1024];
	int n = snprintf(out, sizeof(out),
			"{\"id\":1,\"command\":\"inject\",\"events\":[%.*s]}\n", len - 1,
			events); /* len - 1 drops the trailing comma */
	if (n >= (int)sizeof(out) || write(t->pad_fd, out, n) != n) {
		logmsg("gesture channel broke; gestures return on the next connect");
		pad_close(t);
	}
}

static int tool_key(int fingers) {
	return fingers == 2 ? 333 : fingers == 3 ? 334 : fingers == 4 ? 335 : 328;
}

void tablet_fingers(struct tablet *t, int count, double dx, double dy,
		double scale) {
	if (t->pad_fd < 0 || count < 2 || count > 5)
		return;
	if (t->pad_fingers && t->pad_fingers != count)
		tablet_fingers_up(t);
	/* one pointer unit from a touchpad is about 0.085 mm of finger travel */
	const double unit = 2.5, gap = count == 2 ? 900 : 600;
	char ev[900];
	int n = 0;
#define PUT(...) n += snprintf(ev + n, sizeof(ev) - n, __VA_ARGS__)
	double x0 = 0, y0 = 0;
	for (int i = 0; i < count; i++) {
		double x = PAD_W / 2 + (i - (count - 1) / 2.0) * gap * scale + dx * unit;
		double y = PAD_H / 2 + dy * unit;
		x = fmax(1, fmin(PAD_W - 1, x));
		y = fmax(1, fmin(PAD_H - 1, y));
		if (i == 0) {
			x0 = x;
			y0 = y;
		}
		PUT("3,47,%d,", i);
		if (!t->pad_fingers)
			PUT("3,57,%d,", i + 1);
		PUT("3,53,%d,3,54,%d,", (int)x, (int)y);
	}
	if (!t->pad_fingers)
		PUT("1,330,1,1,%d,1,", tool_key(count));
	PUT("3,0,%d,3,1,%d,0,0,0,", (int)x0, (int)y0);
	t->pad_fingers = count;
	pad_send(t, ev, n);
}

void tablet_fingers_up(struct tablet *t) {
	if (!t->pad_fingers || t->pad_fd < 0)
		return;
	char ev[300];
	int n = 0;
	for (int i = 0; i < t->pad_fingers; i++)
		PUT("3,47,%d,3,57,-1,", i);
	PUT("1,330,0,1,%d,0,0,0,0,", tool_key(t->pad_fingers));
	t->pad_fingers = 0;
	pad_send(t, ev, n);
}
#undef PUT

void tablet_release_all(struct tablet *t) {
	tablet_fingers_up(t);
	t->mx = t->my = t->wx = t->wy = 0;
	t->buttons = 0;
	send_mouse(t, 0, 0, 0, 0);
	tablet_keys(t, 0, (const uint8_t[6]){0});
	tablet_media(t, 0);
}

/* Android speeds the cursor up depending on how fast it was moving during the
 * last half second. So this is a single step taken from rest, starting from
 * where the cursor is known to be; that has a fixed gain. */
void tablet_place(struct tablet *t, enum edge e, double frac, double gain) {
	bool horizontal = e == EDGE_RIGHT || e == EDGE_LEFT;
	double length = horizontal ? t->pos.h : t->pos.w;
	double from = horizontal ? t->pos.y : t->pos.x;
	bool known = t->pos.valid;
	if (t->fresh) { /* a new pointer starts in the middle of the screen */
		from = length / 2;
		known = length > 0;
	}
	t->fresh = false;
	int along = 0;
	if (known && now_ms() - t->last_motion > 550)
		along = (int)lround((frac * length - from) / gain);
	int across = e == EDGE_RIGHT || e == EDGE_BOTTOM ? -32767 : 32767;
	t->mx = t->my = 0;
	send_mouse(t, horizontal ? across : along, horizontal ? along : across,
			0, 0);
}

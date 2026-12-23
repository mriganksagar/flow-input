/* Sends one real gesture to the attached tablet: gesture FINGERS DX DY SCALE */
#include "../src/tablet.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
	static struct tablet t;
	if (argc != 5)
		return 2;
	int fingers = atoi(argv[1]);
	double dx = atof(argv[2]), dy = atof(argv[3]), scale = atof(argv[4]);
	signal(SIGPIPE, SIG_IGN);
	tablet_init(&t);
	tablet_connect(&t);
	for (int i = 0; i < 1000 && !t.ready && tablet_connected(&t); i++) {
		tablet_pump(&t);
		usleep(5000);
	}
	if (!t.ready)
		return 1;
	tablet_create(&t);
	usleep(2000000);
	for (int i = 0; i <= 30; i++) {
		double f = i / 30.0;
		tablet_fingers(&t, fingers, dx * f, dy * f, 1 + (scale - 1) * f);
		usleep(10000);
	}
	tablet_fingers_up(&t);
	usleep(800000);
	tablet_disconnect(&t, NULL);
	return 0;
}

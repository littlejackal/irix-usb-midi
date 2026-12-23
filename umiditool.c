/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * umiditool - try out /hw/umidi.
 *   umiditool dump        print incoming MIDI bytes until interrupted
 *   umiditool note [key]  play one note (default 60, middle C) for half a second
 *   umiditool loop        with MIDI OUT wired to MIDI IN: send, check it returns
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEV "/hw/umidi"

static void
fail(const char *what)
{
	fprintf(stderr, "umiditool: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void
put(int fd, const unsigned char *p, int n)
{
	int w = (int)write(fd, p, n);

	if (w < 0)
		fail("write");
	if (w != n) {
		fprintf(stderr, "umiditool: only %d of %d bytes written\n", w, n);
		exit(1);
	}
}

/* Read what is there, waiting up to ms. Returns 0 on timeout. */
static int
get(int fd, unsigned char *p, int max, int ms)
{
	struct pollfd pf;
	int n;

	pf.fd = fd;
	pf.events = POLLIN;
	pf.revents = 0;
	if ((n = poll(&pf, 1, ms)) < 0)
		fail("poll");
	if (n == 0)
		return 0;
	if ((n = (int)read(fd, p, max)) < 0)
		fail("read");
	return n;
}

static int
loop(int fd)
{
	unsigned char out[262], in[300];
	int n, got = 0, i;

	while (get(fd, in, sizeof in, 100) > 0)
		;			/* drop anything already waiting */
	out[0] = 0x90; out[1] = 60; out[2] = 100;
	out[3] = 0x80; out[4] = 60; out[5] = 64;
	out[6] = 0xf0; out[7] = 0x7d;	/* SysEx, non-commercial ID */
	for (i = 8; i < 261; i++)
		out[i] = i & 0x7f;
	out[261] = 0xf7;
	put(fd, out, sizeof out);
	while (got < (int)sizeof out && (n = get(fd, in + got, sizeof in - got, 1000)) > 0)
		got += n;
	for (i = 0; i < got && i < (int)sizeof out && in[i] == out[i]; i++)
		;
	if (got == (int)sizeof out && i == got) {
		printf("loop: OK, %d bytes returned unchanged\n", got);
		return 0;
	}
	printf("loop: FAILED, sent %d, got %d, first %d match\n",
	    (int)sizeof out, got, i);
	return 1;
}

int
main(int argc, char **argv)
{
	unsigned char buf[256], on[3], off[3];
	int fd, i, n;

	if (argc < 2 || (strcmp(argv[1], "dump") && strcmp(argv[1], "note") &&
	    strcmp(argv[1], "loop"))) {
		fprintf(stderr, "usage: umiditool dump | note [key] | loop\n");
		return 2;
	}
	if ((fd = open(DEV, O_RDWR)) < 0)
		fail(DEV);
	if (!strcmp(argv[1], "loop"))
		return loop(fd);
	if (!strcmp(argv[1], "note")) {
		on[0] = 0x90;
		on[1] = off[1] = argc > 2 ? atoi(argv[2]) & 0x7f : 60;
		on[2] = 100;
		off[0] = 0x80;
		off[2] = 64;
		put(fd, on, 3);
		poll(NULL, 0, 500);
		put(fd, off, 3);
		return 0;
	}
	for (;;) {
		n = get(fd, buf, sizeof buf, -1);
		for (i = 0; i < n; i++)
			printf("%s%02x", buf[i] >= 0x80 && buf[i] < 0xf8 ? "\n" : " ", buf[i]);
		fflush(stdout);
	}
}

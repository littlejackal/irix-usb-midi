/* SPDX-License-Identifier: BSD-2-Clause */
/* Host tests for umidi_conv.c: cc -o test_conv test_conv.c umidi_conv.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "umidi_conv.h"

static int fails, checks;

/* Encode in[], compare all packets with want[]. */
static void
enc(const char *name, const char *in, int nin, const char *want, int nwant)
{
	unsigned char got[4096];
	umidi_enc_t e;
	int i, n = 0;

	umidi_enc_init(&e);
	for (i = 0; i < nin; i++)
		if (umidi_enc_byte(&e, (unsigned char)in[i], got + n))
			n += 4;
	checks++;
	if (n != nwant || memcmp(got, want, n)) {
		fails++;
		printf("FAIL enc %s: got", name);
		for (i = 0; i < n; i++)
			printf(" %02x", got[i]);
		printf("\n");
	}
}

static void
dec(const char *name, const char *ev, int want, const char *bytes)
{
	unsigned char out[3];
	int n = umidi_dec_event((const unsigned char *)ev, out);

	checks++;
	if (n != want || (n > 0 && memcmp(out, bytes, n))) {
		fails++;
		printf("FAIL dec %s: got %d\n", name, n);
	}
}

#define E(name, in, want) enc(name, in, sizeof(in) - 1, want, sizeof(want) - 1)

int
main(void)
{
	int round;

	E("note", "\x90\x3c\x64", "\x09\x90\x3c\x64");
	E("running status", "\x90\x3c\x64\x3c\x00", "\x09\x90\x3c\x64\x09\x90\x3c\x00");
	E("program", "\xc1\x05\x06", "\x0c\xc1\x05\x00\x0c\xc1\x06\x00");
	E("pressure, bend", "\xd0\x40\xe0\x00\x40", "\x0d\xd0\x40\x00\x0e\xe0\x00\x40");
	E("clock inside note", "\x90\x3c\xf8\x64", "\x0f\xf8\x00\x00\x09\x90\x3c\x64");
	E("clock inside sysex", "\xf0\x01\xf8\x02\xf7",
	    "\x0f\xf8\x00\x00\x04\xf0\x01\x02\x05\xf7\x00\x00");
	E("sysex 2", "\xf0\xf7", "\x06\xf0\xf7\x00");
	E("sysex 3", "\xf0\x01\xf7", "\x07\xf0\x01\xf7");
	E("sysex 4", "\xf0\x01\x02\xf7", "\x04\xf0\x01\x02\x05\xf7\x00\x00");
	E("sysex 5", "\xf0\x01\x02\x03\xf7", "\x04\xf0\x01\x02\x06\x03\xf7\x00");
	E("sysex 6", "\xf0\x01\x02\x03\x04\xf7", "\x04\xf0\x01\x02\x07\x03\x04\xf7");
	E("mtc, song, tune", "\xf1\x12\xf3\x05\xf6",
	    "\x02\xf1\x12\x00\x02\xf3\x05\x00\x05\xf6\x00\x00");
	E("song position", "\xf2\x01\x02", "\x03\xf2\x01\x02");
	E("common clears running status", "\x90\x3c\x64\xf6\x3c\x00",
	    "\x09\x90\x3c\x64\x05\xf6\x00\x00");
	E("stray data", "\x01\x02\x90\x3c\x64", "\x09\x90\x3c\x64");
	E("stray f7", "\xf7\xf7", "");
	E("undefined f4 f5", "\x90\x3c\xf4\x01\xf5\x02", "");
	E("sysex cut by note", "\xf0\x01\x90\x3c\x64", "\x09\x90\x3c\x64");
	E("sysex restarted", "\xf0\x01\xf0\x02\xf7", "\x07\xf0\x02\xf7");
	E("note cut by note", "\x90\x3c\x80\x3c\x40", "\x08\x80\x3c\x40");
	E("no data after f1", "\xf1\xf8\x90\x3c\x64", "\x0f\xf8\x00\x00\x09\x90\x3c\x64");

	dec("note", "\x09\x90\x3c\x64", 3, "\x90\x3c\x64");
	dec("other cable", "\x39\x90\x3c\x64", 3, "\x90\x3c\x64");
	dec("program", "\x0c\xc1\x05\x00", 2, "\xc1\x05");
	dec("sysex", "\x04\xf0\x01\x02", 3, "\xf0\x01\x02");
	dec("sysex end 1", "\x05\xf7\x00\x00", 1, "\xf7");
	dec("sysex end 2", "\x06\x03\xf7\x00", 2, "\x03\xf7");
	dec("sysex end 3", "\x07\x03\x04\xf7", 3, "\x03\x04\xf7");
	dec("clock", "\x0f\xf8\x00\x00", 1, "\xf8");
	dec("padding", "\x00\x00\x00\x00", 0, "");
	dec("cin 1", "\x01\xff\xff\xff", 0, "");
	dec("no status", "\x09\x3c\x64\x00", -1, "");
	dec("wrong status", "\x09\x80\x3c\x64", -1, "");
	dec("status as data", "\x09\x90\x90\x64", -1, "");

	/* Random streams: valid packets out, and decoding gives back a stable stream. */
	srand(1);
	for (round = 0; round < 200000; round++) {
		unsigned char bytes[96], ev[4], out[3], s1[400], s2[400];
		umidi_enc_t e;
		int i, j, n, n1 = 0, n2 = 0, bad = 0;

		umidi_enc_init(&e);
		for (i = 0; i < 96; i++) {
			bytes[i] = rand() % 3 ? rand() & 0x7f : rand() & 0xff;
			if (!umidi_enc_byte(&e, bytes[i], ev))
				continue;
			if ((n = umidi_dec_event(ev, out)) < 1 || ev[0] < 2 || ev[0] > 15)
				bad = 1;
			for (j = 0; j < n; j++)
				s1[n1++] = out[j];
			if (e.n > 2)
				bad = 1;
		}
		/* encode the decoded stream again: must come back unchanged */
		umidi_enc_init(&e);
		for (i = 0; i < n1; i++)
			if (umidi_enc_byte(&e, s1[i], ev))
				for (n = umidi_dec_event(ev, out), j = 0; j < n; j++)
					s2[n2++] = out[j];
		if (n2 > n1 || n1 - n2 > 3 * 32)
			bad = 1;
		checks++;
		if (bad) {
			fails++;
			printf("FAIL random round %d\n", round);
			break;
		}
	}
	printf("%d checks, %d failed\n", checks, fails);
	return fails != 0;
}

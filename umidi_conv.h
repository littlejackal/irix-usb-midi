/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Conversion between MIDI bytes and 4-byte USB-MIDI event packets.
 * Written from the USB MIDI 1.0 specification, table 4-1. Portable: no kernel
 * calls, so it can be tested on any machine (see test_conv.c).
 */
#ifndef UMIDI_CONV_H
#define UMIDI_CONV_H

typedef struct umidi_enc {
	unsigned char	status;		/* running status, or 0 */
	unsigned char	sysex;		/* inside a SysEx message */
	unsigned char	n;		/* bytes held in buf */
	unsigned char	need;		/* length of the message being built */
	unsigned char	buf[3];
} umidi_enc_t;

/* Start with no running status and no partial message. */
void umidi_enc_init(umidi_enc_t *e);

/* Feed one MIDI byte. Returns 1 if ev[] now holds an event packet, else 0. */
int umidi_enc_byte(umidi_enc_t *e, unsigned int b, unsigned char ev[4]);

/*
 * Unpack one event packet. Returns the number of MIDI bytes put in out[]
 * (0 to 3), or -1 if the packet is malformed.
 */
int umidi_dec_event(const unsigned char ev[4], unsigned char out[3]);

#endif

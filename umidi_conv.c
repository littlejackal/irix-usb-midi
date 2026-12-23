/* SPDX-License-Identifier: BSD-2-Clause */
/* See umidi_conv.h. */
#include "umidi_conv.h"

void
umidi_enc_init(umidi_enc_t *e)
{
	e->status = e->sysex = e->n = e->need = 0;
	e->buf[0] = e->buf[1] = e->buf[2] = 0;
}

/* Put the n held bytes in a packet with code index number cin, cable 0. */
static int
umidi_enc_emit(umidi_enc_t *e, int cin, unsigned char ev[4])
{
	int i;

	ev[0] = (unsigned char)cin;
	for (i = 0; i < 3; i++)
		ev[i + 1] = i < e->n ? e->buf[i] : 0;
	e->n = 0;
	return 1;
}

int
umidi_enc_byte(umidi_enc_t *e, unsigned int b, unsigned char ev[4])
{
	b &= 0xff;

	if (b >= 0xf8) {		/* real time: may occur anywhere */
		ev[0] = 0x0f;
		ev[1] = (unsigned char)b;
		ev[2] = ev[3] = 0;
		return 1;
	}

	if (b == 0xf7) {		/* end of SysEx */
		e->status = 0;
		if (!e->sysex) {
			e->n = 0;
			return 0;
		}
		e->sysex = 0;
		e->buf[e->n++] = (unsigned char)b;
		return umidi_enc_emit(e, 4 + e->n, ev);
	}

	if (b >= 0x80) {		/* any other status drops a partial message */
		e->sysex = 0;
		e->status = 0;
		e->n = 0;
		switch (b) {
		case 0xf0:
			e->sysex = 1;
			break;
		case 0xf1:
		case 0xf3:
			e->need = 2;
			break;
		case 0xf2:
			e->need = 3;
			break;
		case 0xf4:		/* undefined */
		case 0xf5:
			return 0;
		case 0xf6:
			e->buf[e->n++] = (unsigned char)b;
			return umidi_enc_emit(e, 0x5, ev);
		default:
			e->status = (unsigned char)b;
			e->need = (b & 0xe0) == 0xc0 ? 2 : 3;
			break;
		}
		e->buf[e->n++] = (unsigned char)b;
		return 0;
	}

	if (e->sysex) {
		e->buf[e->n++] = (unsigned char)b;
		return e->n == 3 ? umidi_enc_emit(e, 0x4, ev) : 0;
	}

	if (e->n == 0) {
		if (e->status == 0)
			return 0;	/* data with no status: ignore */
		e->buf[e->n++] = e->status;
	}
	e->buf[e->n++] = (unsigned char)b;
	if (e->n < e->need)
		return 0;
	return umidi_enc_emit(e, e->buf[0] < 0xf0 ? e->buf[0] >> 4 : e->need, ev);
}

int
umidi_dec_event(const unsigned char ev[4], unsigned char out[3])
{
	static const unsigned char len[16] =
	    { 0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1 };
	int cin = ev[0] & 0x0f;		/* the high nibble is the cable: ignored */
	int n = len[cin], i;

	if (cin == 2 || cin == 3 || (cin >= 8 && cin <= 14)) {
		/* a whole message: one status byte, then data bytes */
		if (ev[1] < 0x80 || (cin >= 8 && (ev[1] >> 4) != cin))
			return -1;
		for (i = 1; i < n; i++)
			if (ev[i + 1] >= 0x80)
				return -1;
	}
	for (i = 0; i < n; i++)
		out[i] = ev[i + 1];
	return n;
}

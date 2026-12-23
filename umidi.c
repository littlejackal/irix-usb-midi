/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * umidi - USB MIDI driver for IRIX 6.5.30m, IP35 only.
 *
 * Supports one 552d:4348 "USB Midi" dongle. /hw/umidi is a character device
 * carrying plain MIDI bytes both ways: read, write and poll, one open at a time.
 * The node always exists; opening it fails with ENXIO while no dongle is there.
 *
 * It also claims the dongle's audio-control interface, to keep usbaudio_dd off
 * it: usbaudio_dd panics when a device without audio streams is unplugged.
 *
 * It can never be unloaded. The kernel does not lower a USB driver's use count
 * on unplug, so unregistering would leave a pointer to freed code.
 *
 * The usb_ functions are private to IRIX; all of this comes from the disassembly
 * of IRIX 6.5.30m.   [C] = read in the code   [G] = guess
 *
 * Locking: sc_lock (a sleeping mutex) guards everything in the softc. Transfer
 * callbacks take it too: [C] they run in the USB interrupt thread or inside
 * usb_pipe_close, with no usb locks held. So never hold it over usb_pipe_close.
 * Lifetime: the softc and buffers are never freed.
 */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/cmn_err.h>
#include <sys/conf.h>
#include <sys/cred.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/sema.h>
#include <sys/poll.h>
#include <sys/uio.h>
#include <sys/hwgraph.h>
#include <sys/ddi.h>
#include <sys/mload.h>
#include "umidi_conv.c"

/* ---- IRIX USB interface ---- */

typedef struct usb_iface usb_iface_t;	/* opaque */
typedef struct usb_device usb_device_t;
typedef struct usb_pipe usb_pipe_t;
typedef struct usb_bus usb_bus_t;
typedef struct usb_tb usb_tb_t;

/* [C] status codes */
#define USB_OK		0x625f0000
#define USB_EINVAL	0x625f0005
#define USB_EGONE	0x625f0018	/* what SGI's drivers pass on detach */
#define USB_ENOTMINE	0x625f0019

/* [C] event types */
#define EV_ATTACH	0
#define EV_DETACH	1
#define EV_DISCONNECT	2
#define EV_ACCEPT	3

typedef struct usb_event {
	int		type;		/* [C] +0 */
	int		pad;
	usb_iface_t	*iface;		/* [C] +8 */
} usb_event_t;

/* [C] filled in by usb_dmamap */
typedef struct usb_dma {
	void		*va;		/* +0 */
	void		*map;		/* +8 */
	__uint32_t	bus;		/* +16: address the controller uses */
	__uint32_t	len;		/* +20 */
} usb_dma_t;

extern int usb_driver_register(int (*)(usb_event_t *), char *, int *);
extern usb_device_t *usb_iface_device(usb_iface_t *);
extern usb_bus_t *usb_iface_bus(usb_iface_t *);
extern u_char *usb_iface_desc(usb_iface_t *);
extern int usb_iface_desclen(usb_iface_t *);
extern void *usb_iface_getprivate(usb_iface_t *);
extern void usb_iface_setprivate(usb_iface_t *, void *);
extern int usb_dmamap(usb_bus_t *, void *, int, int, usb_dma_t *);
extern void usb_dmaunmap(usb_dma_t *);
extern int usb_pipe_open(usb_iface_t *, int, u_char *, usb_pipe_t **);
extern int usb_pipe_close(usb_pipe_t *, int);
extern int usb_bulk_trans(usb_pipe_t *, void *, int, int (*)(usb_tb_t *),
	void *, usb_tb_t **, int);
extern void usb_tb_free(usb_tb_t *);

/* [C] fields of a transfer block */
#define TB_LEN(t)	(*(int *)((char *)(t) + 64))
#define TB_LEFT(t)	(*(int *)((char *)(t) + 68))
#define TB_STATUS(t)	(*(int *)((char *)(t) + 72))
#define TB_ARG(t)	(*(void **)((char *)(t) + 80))

/*
 * [C] usb_bulk_trans needs this flag, and a bus address for the buffer.
 * Without it usb_ohci_schedule_bulk refuses the transfer and start_wq_lock
 * retries for ever with a spinlock held, hanging the machine.
 */
#define USB_BULK_BUSADDR 4

/* [C] byte order for data buffers, as usbaudio_dd and the interrupt path use */
#define USB_DMA_DATA	1

/* [C] pointer to the 18-byte device descriptor */
#define DEV_DESC(d)	(*(u_char **)((char *)(d) + 16))

/* ---- driver ---- */

#define UMIDI_VENDOR	0x552d
#define UMIDI_PRODUCT	0x4348

/*
 * [C] A bulk pipe schedules at most 4 transfers at once. Stay within that, so
 * none ever waits in the kernel's own queue, which usb_pipe_close would lose.
 */
#define NXFER		4
/*
 * One cache line per receive buffer. Send buffers are used in rotation and
 * spread out, because the PCI bridge may read ahead or keep an old line [G]:
 * reusing a buffer at once could send stale data.
 */
#define RX_STRIDE	128
#define TX_STRIDE	512
#define NTXBUF		16		/* all buffers fit in one 16 KB page */
#define TX_OFFSET	(NXFER * RX_STRIDE)
#define BUFSIZE		(TX_OFFSET + NTXBUF * TX_STRIDE)
#define RX_MAXPKT	64
#define TX_EVLEN	4		/* some dongles take only one event at once */
#define RXRING		4096		/* bytes; power of 2 */
#define TXRING		1024		/* events; power of 2 */
#define MAXERRS		10		/* errors in a row before giving up */
#define CHUNK		64

typedef struct umidi_xfer {
	int		busy;		/* the USB stack has it */
	int		in;		/* direction */
	u_char		*va;
	__uint32_t	bus;
} umidi_xfer_t;

typedef struct umidi_softc {
	mutex_t		sc_lock;
	sv_t		sc_rxsv, sc_txsv;
	struct pollhead	*sc_ph;

	int		sc_claimed;	/* a dongle owns the fields below */
	int		sc_present;	/* transfers may be started */
	int		sc_plugs;	/* changes at each unplug */
	usb_pipe_t	*sc_inpipe, *sc_outpipe;
	int		sc_inlen;
	u_char		*sc_buf;	/* all transfer buffers */
	usb_dma_t	sc_dma;
	umidi_xfer_t	sc_rx[NXFER], sc_tx[NXFER];
	uint_t		sc_txbuf;	/* next send buffer */
	int		sc_rxerrs, sc_txerrs;
	int		sc_rxstop, sc_txstop;

	int		sc_open;
	int		sc_openplugs;	/* sc_plugs at open */
	umidi_enc_t	sc_enc;
	uint_t		sc_rxhead, sc_rxtail;	/* free-running */
	uint_t		sc_txhead, sc_txtail;
	uint_t		sc_txresv;	/* events promised to writers */
	uint_t		sc_rxlost, sc_badev;
	u_char		sc_rxring[RXRING];
	u_char		sc_txring[TXRING][TX_EVLEN];
} umidi_softc_t;

char *umidi_mversion = M_VERSION;
int umidi_devflag = D_MP;

static char umidi_tag[48] = "umidi";	/* [C] the kernel copies 47 bytes */
static int umidi_drvnum;
static umidi_softc_t umidi_sc;
static int umidi_other;		/* its address marks interfaces only held */

#define RXCOUNT(sc)	((sc)->sc_rxhead - (sc)->sc_rxtail)
#define TXROOM(sc)	(TXRING - ((sc)->sc_txhead - (sc)->sc_txtail) - (sc)->sc_txresv)
/* Does the current open still refer to a dongle that is plugged in? */
#define LIVE(sc)	((sc)->sc_present && (sc)->sc_openplugs == (sc)->sc_plugs)

static int umidi_done(usb_tb_t *);

/* Hand a buffer to the USB stack. Called with sc_lock held. */
static int
umidi_submit(usb_pipe_t *pipe, umidi_xfer_t *x, int len)
{
	int err;

	x->busy = 1;
	err = usb_bulk_trans(pipe, (void *)(__psunsigned_t)x->bus, len,
	    umidi_done, x, NULL, USB_BULK_BUSADDR);
	if (err != USB_OK) {
		/* [C] the only error is "pipe not open", before it is queued */
		x->busy = 0;
		cmn_err(CE_WARN, "umidi: transfer not started, 0x%x\n", err);
	}
	return err;
}

/* Keep all receive buffers queued. Called with sc_lock held. */
static void
umidi_rxstart(umidi_softc_t *sc)
{
	int i;

	for (i = 0; i < NXFER && sc->sc_present && !sc->sc_rxstop; i++)
		if (!sc->sc_rx[i].busy &&
		    umidi_submit(sc->sc_inpipe, &sc->sc_rx[i], sc->sc_inlen) != USB_OK)
			sc->sc_rxstop = 1;
}

/* Send queued events while there are free buffers. Called with sc_lock held. */
static void
umidi_txstart(umidi_softc_t *sc)
{
	umidi_xfer_t *x;
	int i, off;

	for (i = 0; i < NXFER && sc->sc_present && !sc->sc_txstop; i++) {
		x = &sc->sc_tx[i];
		if (x->busy)
			continue;
		if (sc->sc_txhead == sc->sc_txtail)
			break;
		off = TX_OFFSET + (sc->sc_txbuf++ % NTXBUF) * TX_STRIDE;
		x->va = sc->sc_buf + off;
		x->bus = sc->sc_dma.bus + off;
		bcopy(sc->sc_txring[sc->sc_txtail % TXRING], x->va, TX_EVLEN);
		sc->sc_txtail++;
		if (umidi_submit(sc->sc_outpipe, x, TX_EVLEN) != USB_OK)
			sc->sc_txstop = 1;
	}
}

/* Queue received events for the reader. Called with sc_lock held. */
static void
umidi_input(umidi_softc_t *sc, u_char *p, int len)
{
	u_char out[3];
	int i, n;

	if (!sc->sc_open || !LIVE(sc))
		return;
	for (; len >= 4; p += 4, len -= 4) {
		if ((n = umidi_dec_event(p, out)) < 0) {
			sc->sc_badev++;
			continue;
		}
		if (RXCOUNT(sc) + n > RXRING) {
			if (sc->sc_rxlost++ == 0)
				cmn_err(CE_NOTE, "umidi: reader too slow, "
				    "input lost\n");
			continue;
		}
		for (i = 0; i < n; i++)
			sc->sc_rxring[sc->sc_rxhead++ % RXRING] = out[i];
	}
}

/* A transfer has finished, failed, or been thrown away by usb_pipe_close. */
static int
umidi_done(usb_tb_t *tb)
{
	umidi_softc_t *sc = &umidi_sc;
	umidi_xfer_t *x = TB_ARG(tb);
	int status = TB_STATUS(tb);
	int len = TB_LEN(tb) - TB_LEFT(tb);
	int wake = 0;

	usb_tb_free(tb);	/* [C] usb_comp does this; the stack is done with it */

	mutex_lock(&sc->sc_lock, PZERO);
	x->busy = 0;
	if (!sc->sc_present) {
		/* unplugged: just let go of the buffer */
	} else if (x->in) {
		if (status == USB_OK) {
			sc->sc_rxerrs = 0;
			if (len > 0 && len <= sc->sc_inlen)
				umidi_input(sc, x->va, len);
		} else if (++sc->sc_rxerrs >= MAXERRS && !sc->sc_rxstop) {
			sc->sc_rxstop = 1;
			cmn_err(CE_WARN, "umidi: receive failed, 0x%x\n", status);
		}
		umidi_rxstart(sc);
		if (RXCOUNT(sc) != 0 || sc->sc_rxstop) {
			sv_broadcast(&sc->sc_rxsv);
			wake = POLLIN | POLLRDNORM;
		}
	} else {
		if (status == USB_OK) {
			sc->sc_txerrs = 0;
		} else if (++sc->sc_txerrs >= MAXERRS && !sc->sc_txstop) {
			sc->sc_txstop = 1;
			cmn_err(CE_WARN, "umidi: send failed, 0x%x\n", status);
		}
		umidi_txstart(sc);
		sv_broadcast(&sc->sc_txsv);
		wake = POLLOUT;
	}
	if (sc->sc_rxstop || sc->sc_txstop)
		wake |= POLLERR;
	mutex_unlock(&sc->sc_lock);

	if (wake)
		pollwakeup(sc->sc_ph, (short)wake);
	return USB_OK;
}

/* Interface number if this is one of the dongle's, else -1. */
static int
umidi_match(usb_iface_t *iface)
{
	usb_device_t *dev;
	u_char *dd, *id;

	if (iface == NULL || (dev = usb_iface_device(iface)) == NULL)
		return -1;
	if ((dd = DEV_DESC(dev)) == NULL)
		return -1;
	if ((dd[8] | (dd[9] << 8)) != UMIDI_VENDOR ||
	    (dd[10] | (dd[11] << 8)) != UMIDI_PRODUCT)
		return -1;
	if ((id = usb_iface_desc(iface)) == NULL || id[0] < 9 || id[1] != 4)
		return -1;
	if (id[2] == 0 && id[5] == 1 && id[6] == 1)
		return 0;		/* audio control */
	if (id[2] == 1 && id[5] == 1 && id[6] == 3)
		return 1;		/* MIDIStreaming */
	return -1;
}

/* Find the bulk endpoint descriptor for one direction. */
static u_char *
umidi_endpoint(usb_iface_t *iface, int in)
{
	u_char *p = usb_iface_desc(iface);
	int left = usb_iface_desclen(iface);

	while (left >= 2 && p[0] >= 2 && p[0] <= left) {
		if (p[1] == 5 && p[0] >= 7 && (p[3] & 3) == 2 &&
		    ((p[2] & 0x80) != 0) == in)
			return p;
		left -= p[0];
		p += p[0];
	}
	return NULL;
}

/* Set up the MIDI interface. sc_claimed is set, so nothing else touches this. */
static int
umidi_setup(umidi_softc_t *sc, usb_iface_t *iface)
{
	u_char *in = umidi_endpoint(iface, 1), *out = umidi_endpoint(iface, 0);
	usb_bus_t *bus = usb_iface_bus(iface);
	int i, len, err;

	if (in == NULL || out == NULL || bus == NULL) {
		cmn_err(CE_WARN, "umidi: endpoints not found\n");
		return -1;
	}
	len = in[4] | (in[5] << 8);
	if (len < 4 || len > RX_MAXPKT) {
		cmn_err(CE_WARN, "umidi: bad packet size %d\n", len);
		return -1;
	}
	if (sc->sc_buf == NULL)		/* kept for good once allocated */
		sc->sc_buf = kmem_zalloc(BUFSIZE,
		    KM_SLEEP | KM_PHYSCONTIG | KM_CACHEALIGN);
	if (sc->sc_buf == NULL)
		return -1;
	err = usb_dmamap(bus, sc->sc_buf, BUFSIZE, USB_DMA_DATA, &sc->sc_dma);
	if (err != USB_OK || sc->sc_dma.bus == 0) {
		cmn_err(CE_WARN, "umidi: cannot map buffers, 0x%x\n", err);
		return -1;
	}
	for (i = 0; i < NXFER; i++) {
		sc->sc_rx[i].in = 1;
		sc->sc_rx[i].va = sc->sc_buf + i * RX_STRIDE;
		sc->sc_rx[i].bus = sc->sc_dma.bus + i * RX_STRIDE;
		sc->sc_tx[i].in = 0;
	}
	if ((err = usb_pipe_open(iface, -1, in, &sc->sc_inpipe)) != USB_OK) {
		sc->sc_inpipe = NULL;
	} else if ((err = usb_pipe_open(iface, -1, out, &sc->sc_outpipe)) != USB_OK) {
		sc->sc_outpipe = NULL;
		(void)usb_pipe_close(sc->sc_inpipe, USB_EGONE);
		sc->sc_inpipe = NULL;
	}
	if (err != USB_OK) {
		cmn_err(CE_WARN, "umidi: cannot open pipes, 0x%x\n", err);
		usb_dmaunmap(&sc->sc_dma);
		return -1;
	}

	mutex_lock(&sc->sc_lock, PZERO);
	sc->sc_inlen = len;
	sc->sc_rxerrs = sc->sc_txerrs = sc->sc_rxstop = sc->sc_txstop = 0;
	sc->sc_txtail = sc->sc_txhead;
	sc->sc_present = 1;
	mutex_unlock(&sc->sc_lock);
	return 0;
}

static int
umidi_attach(usb_iface_t *iface)
{
	umidi_softc_t *sc = &umidi_sc;
	int n = umidi_match(iface), taken;

	if (n < 0)
		return USB_ENOTMINE;
	/*
	 * From here always return OK: if we turned either interface down,
	 * usbaudio_dd could take it.
	 */
	usb_iface_setprivate(iface, &umidi_other);
	if (n == 0)
		return USB_OK;

	mutex_lock(&sc->sc_lock, PZERO);
	taken = sc->sc_claimed;
	sc->sc_claimed = 1;
	mutex_unlock(&sc->sc_lock);
	if (taken) {
		cmn_err(CE_NOTE, "umidi: only one dongle at a time is supported\n");
		return USB_OK;
	}
	if (umidi_setup(sc, iface) != 0) {
		mutex_lock(&sc->sc_lock, PZERO);
		sc->sc_claimed = 0;
		mutex_unlock(&sc->sc_lock);
		return USB_OK;
	}
	usb_iface_setprivate(iface, sc);
	cmn_err(CE_NOTE, "umidi: dongle ready on /hw/umidi\n");
	return USB_OK;
}

static int
umidi_busy(umidi_softc_t *sc)
{
	int i, n = 0;

	mutex_lock(&sc->sc_lock, PZERO);
	for (i = 0; i < NXFER; i++)
		n += sc->sc_rx[i].busy + sc->sc_tx[i].busy;
	mutex_unlock(&sc->sc_lock);
	return n;
}

/*
 * [C] Called from the hub event thread, which may sleep, before the kernel
 * closes the pipes and frees the device.
 */
static void
umidi_detach(umidi_softc_t *sc)
{
	int i, n;

	/* Under the lock: after this no one starts a transfer or uses a pipe. */
	mutex_lock(&sc->sc_lock, PZERO);
	sc->sc_present = 0;
	sc->sc_plugs++;
	sv_broadcast(&sc->sc_rxsv);
	sv_broadcast(&sc->sc_txsv);
	mutex_unlock(&sc->sc_lock);
	pollwakeup(sc->sc_ph, POLLIN | POLLRDNORM | POLLHUP | POLLERR);

	/*
	 * Transfers to a missing device fail within milliseconds. Let that
	 * happen, so the interrupt thread is idle when the pipes close.
	 */
	for (i = 0; i < 20 && umidi_busy(sc) != 0; i++)
		delay(1);
	(void)usb_pipe_close(sc->sc_inpipe, USB_EGONE);	/* calls umidi_done */
	(void)usb_pipe_close(sc->sc_outpipe, USB_EGONE);
	for (i = 0; i < 20 && (n = umidi_busy(sc)) != 0; i++)
		delay(1);

	if (n != 0) {
		/* Buffers may still be in use: leave them mapped, stay claimed. */
		cmn_err(CE_WARN, "umidi: %d transfers never finished; "
		    "reboot to use the dongle again\n", n);
		return;
	}
	usb_dmaunmap(&sc->sc_dma);
	mutex_lock(&sc->sc_lock, PZERO);
	sc->sc_inpipe = sc->sc_outpipe = NULL;
	sc->sc_claimed = 0;
	mutex_unlock(&sc->sc_lock);
	cmn_err(CE_NOTE, "umidi: dongle unplugged\n");
}

static int
umidi_event(usb_event_t *ev)
{
	void *priv;

	if (ev == NULL || ev->iface == NULL)
		return USB_EINVAL;
	switch (ev->type) {
	case EV_ACCEPT:
		return umidi_match(ev->iface) >= 0 ? USB_OK : USB_ENOTMINE;
	case EV_ATTACH:
		return umidi_attach(ev->iface);
	case EV_DETACH:
	case EV_DISCONNECT:
		priv = usb_iface_getprivate(ev->iface);
		usb_iface_setprivate(ev->iface, NULL);
		if (priv == (void *)&umidi_sc)
			umidi_detach(&umidi_sc);
		return USB_OK;
	}
	return USB_EINVAL;
}

/* ---- entry points ---- */

void
umidi_init(void)
{
	umidi_softc_t *sc = &umidi_sc;
	vertex_hdl_t node;
	int err;

	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, "umidi");
	sv_init(&sc->sc_rxsv, SV_DEFAULT, "umidirx");
	sv_init(&sc->sc_txsv, SV_DEFAULT, "umiditx");
	if ((sc->sc_ph = phalloc(KM_SLEEP)) == NULL)
		return;

	/* Fails if the module is already loaded; then do not register twice. */
	err = hwgraph_char_device_add(hwgraph_root, "umidi", "umidi_", &node);
	if (err != 0) {
		cmn_err(CE_WARN, "umidi: cannot create /hw/umidi, %d\n", err);
		return;
	}
	hwgraph_chmod(node, HWGRAPH_PERM_TTY);

	err = usb_driver_register(umidi_event, umidi_tag, &umidi_drvnum);
	if (err != USB_OK)
		cmn_err(CE_WARN, "umidi: cannot register, 0x%x\n", err);
	else
		cmn_err(CE_NOTE, "umidi: loaded\n");
}

int
umidi_unload(void)
{
	return EBUSY;			/* see the top of the file */
}

/* ARGSUSED */
int
umidi_open(dev_t *devp, int flag, int otyp, cred_t *crp)
{
	umidi_softc_t *sc = &umidi_sc;
	int err = 0;

	mutex_lock(&sc->sc_lock, PZERO);
	if (!sc->sc_present) {
		err = ENXIO;
	} else if (sc->sc_open) {
		err = EBUSY;
	} else {
		sc->sc_open = 1;
		sc->sc_openplugs = sc->sc_plugs;
		sc->sc_rxtail = sc->sc_rxhead;
		sc->sc_rxlost = sc->sc_badev = 0;
		sc->sc_rxerrs = sc->sc_txerrs = sc->sc_rxstop = sc->sc_txstop = 0;
		umidi_enc_init(&sc->sc_enc);
		/* Receiving starts here and goes on until unplugged. */
		umidi_rxstart(sc);
		umidi_txstart(sc);
	}
	mutex_unlock(&sc->sc_lock);
	return err;
}

/* Called on the last close only. Events already queued are still sent. */
/* ARGSUSED */
int
umidi_close(dev_t dev, int flag, int otyp, cred_t *crp)
{
	umidi_softc_t *sc = &umidi_sc;

	mutex_lock(&sc->sc_lock, PZERO);
	sc->sc_open = 0;
	mutex_unlock(&sc->sc_lock);
	return 0;
}

/* Wait on sv, dropping and retaking sc_lock. */
static int
umidi_wait(umidi_softc_t *sc, sv_t *sv, uio_t *uio)
{
	int r;

	if (uio->uio_fmode & (FNDELAY | FNONBLOCK))
		return EAGAIN;
	r = sv_wait_sig(sv, PZERO + 1, &sc->sc_lock, 0);
	mutex_lock(&sc->sc_lock, PZERO);
	return r == -1 ? EINTR : 0;	/* [C] -1 means a signal */
}

/* Return what has arrived, waiting for the first byte. */
/* ARGSUSED */
int
umidi_read(dev_t dev, uio_t *uio, cred_t *crp)
{
	umidi_softc_t *sc = &umidi_sc;
	u_char buf[CHUNK];
	int n, i, err = 0, moved = 0;

	while (uio->uio_resid > 0) {
		mutex_lock(&sc->sc_lock, PZERO);
		while (RXCOUNT(sc) == 0 && !moved && err == 0) {
			if (!LIVE(sc))
				err = ENXIO;
			else if (sc->sc_rxstop)
				err = EIO;
			else
				err = umidi_wait(sc, &sc->sc_rxsv, uio);
		}
		n = 0;
		if (err == 0) {
			n = RXCOUNT(sc);
			if (n > CHUNK)
				n = CHUNK;
			if (n > uio->uio_resid)
				n = (int)uio->uio_resid;
			for (i = 0; i < n; i++)
				buf[i] = sc->sc_rxring[sc->sc_rxtail++ % RXRING];
		}
		mutex_unlock(&sc->sc_lock);
		if (n == 0)
			break;
		if ((err = uiomove(buf, n, UIO_READ, uio)) != 0)
			break;
		moved = 1;
	}
	return err;
}

/* Queue MIDI bytes for sending, waiting while the queue is full. */
/* ARGSUSED */
int
umidi_write(dev_t dev, uio_t *uio, cred_t *crp)
{
	umidi_softc_t *sc = &umidi_sc;
	u_char buf[CHUNK];
	int n, i, err = 0, moved = 0;

	while (uio->uio_resid > 0 && err == 0) {
		/* Set room aside first: each byte makes at most one event. */
		mutex_lock(&sc->sc_lock, PZERO);
		while (err == 0) {
			if (!LIVE(sc))
				err = ENXIO;
			else if (sc->sc_txstop)
				err = EIO;
			else if (TXROOM(sc) >= CHUNK)
				break;
			else
				err = umidi_wait(sc, &sc->sc_txsv, uio);
		}
		if (err == 0)
			sc->sc_txresv += CHUNK;
		mutex_unlock(&sc->sc_lock);
		if (err != 0)
			break;

		n = uio->uio_resid < CHUNK ? (int)uio->uio_resid : CHUNK;
		err = uiomove(buf, n, UIO_WRITE, uio);

		mutex_lock(&sc->sc_lock, PZERO);
		sc->sc_txresv -= CHUNK;
		if (err == 0 && !LIVE(sc))
			err = ENXIO;
		if (err == 0) {
			for (i = 0; i < n; i++)
				if (umidi_enc_byte(&sc->sc_enc, buf[i],
				    sc->sc_txring[sc->sc_txhead % TXRING]))
					sc->sc_txhead++;
			umidi_txstart(sc);
			moved = 1;
		}
		mutex_unlock(&sc->sc_lock);
	}
	/* Part written: report that, not the reason for stopping. */
	if (moved && (err == EAGAIN || err == EINTR))
		err = 0;
	return err;
}

/* ARGSUSED */
int
umidi_poll(dev_t dev, short events, int anyyet, short *reventsp,
	struct pollhead **phpp, unsigned int *genp)
{
	umidi_softc_t *sc = &umidi_sc;
	short r = 0;

	/* [C] as nsmidi: read the generation before looking at the state */
	*genp = POLLGEN(sc->sc_ph);
	mutex_lock(&sc->sc_lock, PZERO);
	if (RXCOUNT(sc) != 0)
		r |= events & (POLLIN | POLLRDNORM);
	if (!LIVE(sc))
		r |= POLLHUP;
	else if (sc->sc_rxstop || sc->sc_txstop)
		r |= POLLERR;
	else if (TXROOM(sc) >= CHUNK)
		r |= events & POLLOUT;
	mutex_unlock(&sc->sc_lock);
	*reventsp = r;
	if (r == 0 && !anyyet)
		*phpp = sc->sc_ph;
	return 0;
}

/* ---- i8251 USART: X1 RS-232C interface board (CZ-8RS) ----
	The CZ-8RS is an expansion-slot card built around an
	Intel 8251 USART. Its I/O address bits 7-4 and its
	interrupt vector are set by DIP switches; this model is
	the card at the 0 setting, decoding:

	  0x0c00  R/W  8251 data
	  0x0c01  R/W  8251 control (write) / status (read)
	  0x0c02  W    reset transmit interrupt (IEO)
	  0x0c03  W    reset receive interrupt (IEO)
	  0x0c04  W    enable transmit interrupt
	  0x0c05  W    disable transmit interrupt
	  0x0c06  W    enable receive interrupt
	  0x0c07  W    disable receive interrupt

	The rest of page 0x0c is left open (reads 0xff).
	The interrupt registers are latched (and saved in the
	state) but the card's Z80 daisy-chain interrupt is not
	raised: its priority and DIP vector are not modelled,
	so software has to poll the status register.

	This is not the X1turbo's built-in RS-232C port, which
	is a Z80 SIO at 0x1f90 (io/sio.c).

	Host bridge (desktop POSIX builds only): when the
	environment variable XMIL_SERIAL names a character
	device (in practice the slave side of a PTY), it is
	opened once when the core starts and switched to raw
	mode. With XMIL_SERIAL unset, or on other platforms,
	the card is present but unconnected: transmissions
	drain on schedule, RxRDY never sets and DSR reads 0.
	The device is not touched on reset or state load.

	Baud model: the card's baud generator is DIP-selected;
	it is taken as a 153,600 Hz TxC/RxC clock, so the mode
	word's x16 divider gives 9600 baud. The frame time
	(start + data + parity + stop bits) paces both
	directions in emulated CPU clocks: TxRDY / TxEMPTY
	follow the shift register, and at most one received
	byte is taken from the host per frame time.

	Register model, following the Intel datasheet:
	  - after reset (or an internal-reset command) the
	    first control write is the mode instruction; in
	    sync mode one (SCS=1) or two sync characters
	    follow; then control writes are commands.
	  - status: TxRDY = transmit holding buffer empty
	    (not gated by TxEN/CTS; only the pin is), RxRDY =
	    receive buffer full while RxE is set, TxEMPTY =
	    holding buffer and shift register both empty,
	    PE/OE/FE latched, SYNDET = 0, DSR = host attached.
	  - receive buffer: one byte, as on the chip. The
	    host device is read only when the buffer is empty,
	    so the PTY's own buffer stands in for the far end
	    and no overrun occurs.
	  - transmit: a write fills the holding buffer; it
	    moves to the shift register when that frees and
	    TxEN is set (data written with TxEN off waits).
	    A byte goes to the host when its frame time has
	    elapsed; if the host is not draining, it stays in
	    the shift register and TxEMPTY stays low.
	  - commands: TxEN, RxE, ER, IR honoured; DTR, RTS,
	    SBRK and EH accepted (no pins surfaced). */

#include	"compiler.h"
#include	"pccore.h"
#include	"iocore.h"
#include	"z80core.h"
#include	<stdlib.h>

#if (defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || \
	 defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)) && \
	!defined(__EMSCRIPTEN__) && !defined(VITA) && !defined(__vita__) && \
	!defined(__SWITCH__) && !defined(_3DS) && !defined(GEKKO) && \
	!defined(WIIU) && !defined(PSP) && !defined(_EE)
#define	USART_HOSTBRIDGE
#include	<fcntl.h>
#include	<unistd.h>
#include	<errno.h>
#include	<termios.h>
#endif

#define	USART_BAUDCLK		153600	/* assumed TxC/RxC of the card */
#define	USART_RETRY_CLK		2000	/* host-not-draining retry */

#define	USART_EMPTY			0x100	/* txhold/txshift/rxbuf empty */

enum {
	USART_ST_TXRDY		= 0x01,
	USART_ST_RXRDY		= 0x02,
	USART_ST_TXEMPTY	= 0x04,
	USART_ST_ERRMASK	= 0x38,		/* PE 08, OE 10, FE 20 */
	USART_ST_DSR		= 0x80,

	USART_CMD_TXEN		= 0x01,
	USART_CMD_RXE		= 0x04,
	USART_CMD_ER		= 0x10,
	USART_CMD_IR		= 0x40,

	USART_INT_TX		= 0x01,		/* intena bits */
	USART_INT_RX		= 0x02
};

	USART	usart;

#if defined(USART_HOSTBRIDGE)
static	int		usart_hostfd = -1;	/* -1 = unconnected */
#endif

/* clocks per frame at the nominal baud */
static UINT32 usart_frameclk(void) {

	UINT32	clk;
	UINT	bits;
	UINT	factor;

	clk = xmilcfg.X1_CPU_CLOCK;
	if (clk == 0) {
		clk = 4000000;
	}
	switch (usart.mode & 3) {
		case 1:	factor = 1; break;
		case 3:	factor = 64; break;
		default: factor = 16; break;	/* x16; sync: not timed */
	}
	bits = 1							/* start */
	     + 5 + ((usart.mode >> 2) & 3)		/* data 5..8 */
	     + ((usart.mode & 0x10) ? 1 : 0);	/* parity */
	/* stop: 00 invalid (1), 01 = 1, 10 = 1.5, 11 = 2;
	   1.5 rounds up to 2 (half a bit on TxEMPTY). */
	bits += (((usart.mode >> 6) & 3) >= 2) ? 2 : 1;
	/* clk <= 20MHz, bits <= 12: clk * bits < 2^32 */
	return((clk * bits) / (USART_BAUDCLK / factor));
}

/* Move bytes between the chip and the host device. Called
   on every register access: the guest polls the status
   register in its wait loops, which is when a real card's
   wires would be moving. Host syscalls are bounded to one
   per frame time in each direction. */
static void usart_pump(void) {

	UINT32	now;
#if defined(USART_HOSTBRIDGE)
	UINT8	b;
	ssize_t	n;
#endif

	now = (UINT32)CPU_CLOCKCOUNT;

	/* transmitter: retire frames whose time has come */
	while (!(usart.txshift & USART_EMPTY)) {
		if ((SINT32)(now - usart.txdone) < 0) {
			break;							/* still sending */
		}
#if defined(USART_HOSTBRIDGE)
		if (usart_hostfd >= 0) {
			b = (UINT8)usart.txshift;
			n = write(usart_hostfd, &b, 1);
			if ((n < 0) &&
				((errno == EAGAIN) || (errno == EWOULDBLOCK) ||
				 (errno == EINTR))) {
				usart.txdone = now + USART_RETRY_CLK;
				break;
			}
			/* other errors: the byte is gone, as on a
			   wire whose far end vanished */
		}
#endif
		usart.txshift = USART_EMPTY;
		if ((!(usart.txhold & USART_EMPTY)) &&
			(usart.cmd & USART_CMD_TXEN)) {
			usart.txshift = usart.txhold;
			usart.txhold = USART_EMPTY;
			usart.txdone += usart_frameclk();
			if ((SINT32)(now - usart.txdone) > 0) {
				usart.txdone = now + usart_frameclk();
			}
		}
	}
	/* held byte waiting for the shift register (TxEN was
	   off, or the shift register drained earlier) */
	if ((usart.txshift & USART_EMPTY) &&
		(!(usart.txhold & USART_EMPTY)) &&
		(usart.cmd & USART_CMD_TXEN)) {
		usart.txshift = usart.txhold;
		usart.txhold = USART_EMPTY;
		usart.txdone = now + usart_frameclk();
	}

	/* receiver: one byte per frame time into the buffer */
#if defined(USART_HOSTBRIDGE)
	if ((usart_hostfd >= 0) && (usart.cmd & USART_CMD_RXE) &&
		(usart.rxbuf & USART_EMPTY) &&
		((SINT32)(now - usart.rxnext) >= 0)) {
		usart.rxnext = now + usart_frameclk();
		n = read(usart_hostfd, &b, 1);
		if (n == 1) {
			usart.rxbuf = b;
		}
	}
#endif
}

void usart_initialize(void) {

#if defined(USART_HOSTBRIDGE)
	const char		*path;
	struct termios	tio;

	usart_deinitialize();
	path = getenv("XMIL_SERIAL");
	if ((path == NULL) || (path[0] == '\0')) {
		return;
	}
	usart_hostfd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (usart_hostfd < 0) {
		return;
	}
	if (isatty(usart_hostfd) && (tcgetattr(usart_hostfd, &tio) == 0)) {
		/* raw mode, spelled out (cfmakeraw is not POSIX) */
		tio.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP |
						 INLCR | IGNCR | ICRNL | IXON);
		tio.c_oflag &= ~OPOST;
		tio.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
		tio.c_cflag &= ~(CSIZE | PARENB);
		tio.c_cflag |= CS8;
		tcsetattr(usart_hostfd, TCSANOW, &tio);
	}
#endif
}

void usart_deinitialize(void) {

#if defined(USART_HOSTBRIDGE)
	if (usart_hostfd >= 0) {
		close(usart_hostfd);
		usart_hostfd = -1;
	}
#endif
}

static void usart_chipreset(void) {

	usart.mode = 0;
	usart.cmd = 0;
	usart.phase = 0;
	usart.syncleft = 0;
	usart.err = 0;
	usart.rxlast = 0;
	usart.txhold = USART_EMPTY;
	usart.txshift = USART_EMPTY;
	usart.rxbuf = USART_EMPTY;
}

void usart_reset(void) {

	usart_chipreset();
	usart.intena = 0;
	usart.txdone = 0;
	usart.rxnext = 0;
}

static REG8 usart_status(void) {

	REG8	ret;

	ret = 0;
	if (usart.txhold & USART_EMPTY) {
		ret |= USART_ST_TXRDY;
	}
	if ((usart.cmd & USART_CMD_RXE) && (!(usart.rxbuf & USART_EMPTY))) {
		ret |= USART_ST_RXRDY;
	}
	if ((usart.txhold & USART_EMPTY) && (usart.txshift & USART_EMPTY)) {
		ret |= USART_ST_TXEMPTY;
	}
	ret |= usart.err & USART_ST_ERRMASK;
#if defined(USART_HOSTBRIDGE)
	if (usart_hostfd >= 0) {
		ret |= USART_ST_DSR;
	}
#endif
	return(ret);
}

static void usart_ctrl(REG8 dat) {

	if (usart.phase == 0) {						/* mode */
		usart.mode = dat;
		if ((dat & 3) == 0) {					/* sync mode */
			usart.syncleft = (dat & 0x80) ? 1 : 2;	/* SCS */
			usart.phase = 1;
		}
		else {
			usart.phase = 2;
		}
		return;
	}
	if (usart.phase == 1) {						/* sync chars */
		if (--usart.syncleft == 0) {
			usart.phase = 2;
		}
		return;
	}
	if (dat & USART_CMD_IR) {					/* internal reset */
		usart_chipreset();
		return;
	}
	usart.cmd = dat;
	if (dat & USART_CMD_ER) {
		usart.err = 0;
	}
}

void IOOUTCALL usart_o(UINT port, REG8 dat) {

	if (port & 0xf8) {
		return;									/* not decoded */
	}
	usart_pump();
	switch (port & 7) {
		case 0:									/* data */
			if (usart.txhold & USART_EMPTY) {
				usart.txhold = dat;
				usart_pump();				/* to the shift reg */
			}
			/* a write while the holding buffer is full is
			   lost, as on the chip */
			break;

		case 1:
			usart_ctrl(dat);
			usart_pump();					/* TxEN may release */
			break;

		case 4:	usart.intena |= USART_INT_TX;	break;
		case 5:	usart.intena &= ~USART_INT_TX;	break;
		case 6:	usart.intena |= USART_INT_RX;	break;
		case 7:	usart.intena &= ~USART_INT_RX;	break;

		default:								/* 2, 3: IEO reset */
			break;
	}
}

REG8 IOINPCALL usart_i(UINT port) {

	if (port & 0xf8) {
		return(0xff);							/* not decoded */
	}
	switch (port & 7) {
		case 0:
			usart_pump();
			if (!(usart.rxbuf & USART_EMPTY)) {
				usart.rxlast = (UINT8)usart.rxbuf;
				usart.rxbuf = USART_EMPTY;
			}
			return(usart.rxlast);

		case 1:
			usart_pump();
			return(usart_status());

		default:								/* write-only */
			return(0xff);
	}
}


/* i8251 USART for the X1 RS-232C card (CZ-8RS).
   See usart.c for the model. */

typedef struct {
	UINT8	mode;		/* mode instruction byte */
	UINT8	cmd;		/* last command instruction byte */
	UINT8	phase;		/* 0=mode, 1=sync chars, 2=command */
	UINT8	syncleft;	/* sync characters still expected */
	UINT8	err;		/* latched PE(08) OE(10) FE(20) */
	UINT8	rxlast;		/* last byte read (empty-read value) */
	UINT8	intena;		/* card interrupt enables (latched) */
	UINT8	rsv0;
	UINT16	txhold;		/* holding buffer (0x100 = empty) */
	UINT16	txshift;	/* shift register (0x100 = empty) */
	UINT16	rxbuf;		/* receive buffer (0x100 = empty) */
	UINT16	rsv1;
	UINT32	txdone;		/* CPU clock when the frame has left */
	UINT32	rxnext;		/* CPU clock of the next host read */
} USART;

#ifdef __cplusplus
extern "C" {
#endif

extern	USART	usart;

void IOOUTCALL usart_o(UINT port, REG8 dat);
REG8 IOINPCALL usart_i(UINT port);

void usart_initialize(void);
void usart_deinitialize(void);
void usart_reset(void);

#ifdef __cplusplus
}
#endif

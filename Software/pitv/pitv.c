/*
 * PiTV: shows video from the Raspberry Pi (the pitv service) on a HAM6
 * screen. The Pi decodes the video, turns each frame into HAM6 and writes
 * it straight into one of two bitplane buffers in A314 chip memory; the
 * Amiga only switches between the buffers and sets the 16 colours, on the
 * vertical blank.
 *
 * Needs the trapdoor version of A314 with its memory as chip memory, as
 * VideoPlayer does. Esc (or Ctrl-C) quits.
 *
 *   PiTV PLAY <item> [EVERY <n>]
 *       plays a Jellyfin item (its id), showing a new frame every n
 *       vertical blanks (default 2: 25 frames a second on PAL)
 */

#include <exec/types.h>
#include <exec/interrupts.h>
#include <exec/memory.h>
#include <devices/inputevent.h>
#include <dos/dos.h>
#include <graphics/gfxbase.h>
#include <graphics/view.h>
#include <hardware/intbits.h>
#include <intuition/intuition.h>
#include <proto/alib.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../a314device/a314.h"
#include "../a314device/proto_a314.h"

#define SERVICE_NAME "pitv"
#define WIDTH 320
#define DEPTH 6
#define COLOURS 16
#define KEY_ESC 0x45

/* Messages are a type byte, a length byte and that many bytes */
/* Amiga -> Pi */
#define MSG_HELLO 'H'   /* version, width, height, vblank rate, 2 buffer addresses */
#define MSG_PLAY 'P'    /* item id */
#define MSG_FRAME 'F'   /* buffer: fill that buffer */
/* Pi -> Amiga */
#define MSG_SHOW 'S'    /* 16 colours: the buffer is filled */
#define MSG_NONE 'N'    /* nothing to show this time */
#define MSG_END 'E'     /* the item has ended */
#define MSG_TEXT 'T'    /* a message for the user (e.g. an error) */

#define PROTOCOL_VERSION 2

struct VBlankData {
	struct Task *task;
	ULONG signal;
};

extern void VBlankServer(void);

struct IntuitionBase *IntuitionBase;
struct GfxBase *GfxBase;
struct Library *A314Base;

static struct MsgPort *mp;
static struct A314_IORequest *cmsg, *rmsg, *wmsg;
static ULONG socket;
static UBYTE arbuf[256], awbuf[256];
static BOOL pending_read, pending_write, stream_closed, waiting_frame, ended;
static UBYTE inbuf[512];        /* the stream from the Pi, until whole messages are in */
static int inlen;

static struct Screen *screen;
static struct Window *window;
static UBYTE *buffers[2];
static int height, back;        /* back: the buffer the Pi fills next */
static ULONG plane_size;

static struct VBlankData vblank_data;
static struct Interrupt vblank_interrupt;
static ULONG vblanks;
static ULONG frames_shown;

/* Messages go to the program's output (Output()), which is what a
   redirection such as "Run >log PiTV" gives */
static void say(const char *fmt, ...)
{
	char text[300];
	va_list ap;
	BPTR out = Output();
	va_start(ap, fmt);
	vsprintf(text, fmt, ap);
	va_end(ap);
	if (out)
		Write(out, text, strlen(text));
}

static void start_cmd(struct A314_IORequest *ior, UWORD command, UBYTE *buffer, int length)
{
	ior->a314_Request.io_Command = command;
	ior->a314_Request.io_Error = 0;
	ior->a314_Socket = socket;
	ior->a314_Buffer = buffer;
	ior->a314_Length = length;
	SendIO((struct IORequest *)ior);
}

static LONG do_cmd(struct A314_IORequest *ior, UWORD command, UBYTE *buffer, int length)
{
	start_cmd(ior, command, buffer, length);
	return WaitIO((struct IORequest *)ior);
}

static void start_read(void)
{
	start_cmd(rmsg, A314_READ, arbuf, sizeof(arbuf));
	pending_read = TRUE;
}

static void put_long(UBYTE *p, ULONG v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

static void request_frame(void)
{
	awbuf[0] = MSG_FRAME;
	awbuf[1] = 1;
	awbuf[2] = back;
	start_cmd(wmsg, A314_WRITE, awbuf, 3);
	pending_write = TRUE;
	waiting_frame = TRUE;
}

static void show(UBYTE *colours)
{
	UBYTE *b = buffers[back];
	UWORD *ct = (UWORD *)screen->ViewPort.ColorMap->ColorTable;
	int i;

	for (i = 0; i < COLOURS; i++)
		ct[i] = (colours[2 * i] << 8) | colours[2 * i + 1];
	for (i = 0; i < DEPTH; i++)
		screen->BitMap.Planes[i] = b + i * plane_size;
	MakeScreen(screen);
	RethinkDisplay();
	back ^= 1;
	frames_shown++;
}

static void handle_message(UBYTE kind, UBYTE *payload, int length)
{
	switch (kind) {
	case MSG_SHOW:
		if (length >= 2 * COLOURS)
			show(payload);
		waiting_frame = FALSE;
		break;
	case MSG_NONE:
		waiting_frame = FALSE;
		break;
	case MSG_END:
		/* The Pi sends this only when it isn't writing a frame: it
		   answers any request, and nothing more will be written */
		ended = TRUE;
		waiting_frame = FALSE;
		break;
	case MSG_TEXT:
		{
		char text[256];
		memcpy(text, payload, length);
		text[length] = 0;
		say("%s\n", text);
	}
		break;
	}
}

static void handle_read(void)
{
	int length, used = 0;

	pending_read = FALSE;
	if (rmsg->a314_Request.io_Error != A314_READ_OK) {
		stream_closed = TRUE;
		waiting_frame = FALSE;
		return;
	}
	length = rmsg->a314_Length;
	if (inlen + length > sizeof(inbuf))
		inlen = 0;      /* can't happen: messages are at most 257 bytes */
	memcpy(inbuf + inlen, arbuf, length);
	inlen += length;
	while (inlen - used >= 2 && inlen - used >= 2 + inbuf[used + 1]) {
		handle_message(inbuf[used], inbuf + used + 2, inbuf[used + 1]);
		used += 2 + inbuf[used + 1];
	}
	memmove(inbuf, inbuf + used, inlen - used);
	inlen -= used;
	start_read();
}

static BOOL open_display(void)
{
	static struct BitMap bm;
	struct NewScreen ns;
	struct NewWindow nw;
	int i;

	height = (GfxBase->DisplayFlags & PAL) ? 256 : 200;
	plane_size = (WIDTH / 8) * height;
	for (i = 0; i < 2; i++) {
		buffers[i] = AllocMem(plane_size * DEPTH, MEMF_A314 | MEMF_CHIP | MEMF_CLEAR);
		if (!buffers[i]) {
			say("Not enough A314 chip memory (PiTV needs the trapdoor A314 as chip memory)\n");
			return FALSE;
		}
	}

	InitBitMap(&bm, DEPTH, WIDTH, height);
	for (i = 0; i < DEPTH; i++)
		bm.Planes[i] = buffers[0] + i * plane_size;

	memset(&ns, 0, sizeof(ns));
	ns.Width = WIDTH;
	ns.Height = height;
	ns.Depth = DEPTH;
	ns.DetailPen = 0;
	ns.BlockPen = 1;
	ns.ViewModes = HAM;
	ns.Type = CUSTOMSCREEN | CUSTOMBITMAP | SCREENQUIET;
	ns.DefaultTitle = (UBYTE *)"PiTV";
	ns.CustomBitMap = &bm;
	screen = OpenScreen(&ns);
	if (!screen) {
		say("Unable to open the screen\n");
		return FALSE;
	}

	/* A window for the keys, which shows nothing */
	memset(&nw, 0, sizeof(nw));
	nw.Width = WIDTH;
	nw.Height = height;
	nw.DetailPen = (UBYTE)-1;
	nw.BlockPen = (UBYTE)-1;
	nw.IDCMPFlags = RAWKEY;
	nw.Flags = BACKDROP | BORDERLESS | ACTIVATE | RMBTRAP | SIMPLE_REFRESH | NOCAREREFRESH;
	nw.Screen = screen;
	nw.Type = CUSTOMSCREEN;
	window = OpenWindow(&nw);
	if (!window) {
		say("Unable to open the window\n");
		return FALSE;
	}
	return TRUE;
}

int main(int argc, char **argv)
{
	int every = 2, rc = 0, i;
	char *item = NULL;
	BOOL quit = FALSE, connected = FALSE, vblank_added = FALSE;
	BYTE vblank_bit = -1;
	ULONG next_at = 0, started_at = 0, rate;

	for (i = 1; i < argc - 1; i++) {
		if (!strcmp(argv[i], "EVERY") || !strcmp(argv[i], "every"))
			every = atoi(argv[i + 1]);
		if (!strcmp(argv[i], "PLAY") || !strcmp(argv[i], "play"))
			item = argv[i + 1];
	}
	if (!item || strlen(item) > 200) {
		say("Usage: PiTV PLAY <item> [EVERY <n>]\n");
		return 10;
	}
	if (every < 1)
		every = 1;

	IntuitionBase = (struct IntuitionBase *)OpenLibrary("intuition.library", 0);
	GfxBase = (struct GfxBase *)OpenLibrary("graphics.library", 0);
	mp = CreatePort(NULL, 0);
	cmsg = (struct A314_IORequest *)CreateExtIO(mp, sizeof(struct A314_IORequest));
	if (!IntuitionBase || !GfxBase || !mp || !cmsg)
		return 20;
	if (OpenDevice(A314_NAME, 0, (struct IORequest *)cmsg, 0) != 0) {
		say("Unable to open a314.device\n");
		rc = 20;
		goto out_port;
	}
	A314Base = &(cmsg->a314_Request.io_Device->dd_Library);
	rmsg = (struct A314_IORequest *)CreateExtIO(mp, sizeof(struct A314_IORequest));
	wmsg = (struct A314_IORequest *)CreateExtIO(mp, sizeof(struct A314_IORequest));
	if (!rmsg || !wmsg) {
		rc = 20;
		goto out_device;
	}
	memcpy(rmsg, cmsg, sizeof(struct A314_IORequest));
	memcpy(wmsg, cmsg, sizeof(struct A314_IORequest));

	socket = (ULONG)FindTask(NULL);
	cmsg->a314_Request.io_Command = A314_CONNECT;
	if (do_cmd(cmsg, A314_CONNECT, (UBYTE *)SERVICE_NAME, strlen(SERVICE_NAME)) != A314_CONNECT_OK) {
		say("Unable to connect to the pitv service on the Pi\n");
		rc = 20;
		goto out_device;
	}
	connected = TRUE;

	if (!open_display()) {
		rc = 20;
		goto out_display;
	}

	awbuf[0] = MSG_HELLO;
	awbuf[1] = 15;
	awbuf[2] = PROTOCOL_VERSION;
	awbuf[3] = WIDTH >> 8;
	awbuf[4] = WIDTH & 255;
	awbuf[5] = height >> 8;
	awbuf[6] = height & 255;
	awbuf[7] = 0;
	awbuf[8] = (GfxBase->DisplayFlags & PAL) ? 50 : 60;
	put_long(&awbuf[9], TranslateAddressA314(buffers[0]));
	put_long(&awbuf[13], TranslateAddressA314(buffers[1]));
	if (do_cmd(wmsg, A314_WRITE, awbuf, 17) != A314_WRITE_OK) {
		rc = 20;
		goto out_display;
	}
	awbuf[0] = MSG_PLAY;
	awbuf[1] = strlen(item);
	memcpy(&awbuf[2], item, awbuf[1]);
	if (do_cmd(wmsg, A314_WRITE, awbuf, 2 + awbuf[1]) != A314_WRITE_OK) {
		say("The pitv service on the Pi ended the connection\n");
		stream_closed = TRUE;
		rc = 10;
		goto out_display;
	}
	rate = awbuf[8];
	back = 1;               /* buffer 0 is on show */
	start_read();

	vblank_bit = AllocSignal(-1);
	if (vblank_bit < 0) {
		rc = 20;
		goto out_display;
	}
	vblank_data.task = FindTask(NULL);
	vblank_data.signal = 1L << vblank_bit;
	vblank_interrupt.is_Node.ln_Type = NT_INTERRUPT;
	vblank_interrupt.is_Node.ln_Pri = -60;
	vblank_interrupt.is_Node.ln_Name = "PiTV vblank";
	vblank_interrupt.is_Data = (APTR)&vblank_data;
	vblank_interrupt.is_Code = VBlankServer;
	AddIntServer(INTB_VERTB, &vblank_interrupt);
	vblank_added = TRUE;

	while (!quit && !stream_closed && !ended) {
		ULONG portsig = 1L << mp->mp_SigBit, winsig = 1L << window->UserPort->mp_SigBit;
		ULONG sig = Wait(portsig | winsig | (1L << vblank_bit) | SIGBREAKF_CTRL_C);
		struct Message *msg;
		struct IntuiMessage *im;

		if (sig & (1L << vblank_bit)) {
			vblanks++;
			if (!waiting_frame && !pending_write && vblanks >= next_at) {
				if (!started_at)
					started_at = vblanks;
				request_frame();
				next_at = vblanks + every;
			}
		}
		if (sig & portsig)
			while ((msg = GetMsg(mp))) {
				if (msg == (struct Message *)rmsg)
					handle_read();
				else if (msg == (struct Message *)wmsg) {
					pending_write = FALSE;
					if (wmsg->a314_Request.io_Error != A314_WRITE_OK)
						stream_closed = TRUE;
				}
			}
		while ((im = (struct IntuiMessage *)GetMsg(window->UserPort))) {
			if (im->Class == RAWKEY && im->Code == KEY_ESC)
				quit = TRUE;
			ReplyMsg((struct Message *)im);
		}
		if (sig & SIGBREAKF_CTRL_C)
			quit = TRUE;
	}

	if (frames_shown && vblanks > started_at)
		say("%lu frames in %lu vertical blanks (%lu.%lu frames a second)\n",
			frames_shown, vblanks - started_at,
			frames_shown * rate / (vblanks - started_at),
			frames_shown * rate * 10 / (vblanks - started_at) % 10);

out_display:
	if (vblank_added)
		RemIntServer(INTB_VERTB, &vblank_interrupt);
	if (vblank_bit >= 0)
		FreeSignal(vblank_bit);

	/* The Pi may be writing a frame into a buffer: wait for its answer (or
	   the end of the stream) before giving the memory back */
	if (connected) {
		ULONG waited = 0;
		while ((waiting_frame || pending_write) && !stream_closed && waited < 100) {
			struct Message *msg;
			Delay(2);
			waited++;
			while ((msg = GetMsg(mp))) {
				if (msg == (struct Message *)rmsg)
					handle_read();
				else if (msg == (struct Message *)wmsg)
					pending_write = FALSE;
			}
		}
		/* a314.device can't abort a request: after the reset, the pending
		   ones end by themselves */
		if (!stream_closed)
			do_cmd(cmsg, A314_RESET, NULL, 0);
		if (pending_read)
			WaitIO((struct IORequest *)rmsg);
		if (pending_write)
			WaitIO((struct IORequest *)wmsg);
	}
	if (window)
		CloseWindow(window);
	if (screen)
		CloseScreen(screen);
	if (waiting_frame && !stream_closed)
		say("The Pi didn't answer; leaving its buffers allocated to be safe\n");
	else
		for (i = 0; i < 2; i++)
			if (buffers[i])
				FreeMem(buffers[i], plane_size * DEPTH);
out_device:
	if (wmsg)
		DeleteExtIO((struct IORequest *)wmsg);
	if (rmsg)
		DeleteExtIO((struct IORequest *)rmsg);
	CloseDevice((struct IORequest *)cmsg);
out_port:
	DeleteExtIO((struct IORequest *)cmsg);
	DeletePort(mp);
	CloseLibrary((struct Library *)GfxBase);
	CloseLibrary((struct Library *)IntuitionBase);
	return rc;
}

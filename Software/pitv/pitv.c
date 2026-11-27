/*
 * PiTV: films and TV from a Jellyfin server, played on the Amiga in HAM6,
 * through the pitv service on the Raspberry Pi.
 *
 * The browser, a window on the Workbench, lists the server's libraries,
 * their folders (series, seasons) and their films and episodes. The Pi
 * does all of the work of playing: it decodes the video, turns each frame
 * into HAM6 and writes it straight into one of two bitplane buffers in
 * A314 chip memory; the Amiga only switches between the buffers and sets
 * the 16 colours, on the vertical blank. The sound goes through PiAudio.
 *
 * Needs the trapdoor version of A314 with its memory as chip memory, as
 * VideoPlayer does. Esc stops playing.
 *
 *   PiTV [PLAY <item>] [EVERY <n>]
 *       PLAY plays an item (a Jellyfin item id) at once, without the
 *       browser; EVERY shows a new frame every n vertical blanks (default
 *       2: 25 frames a second on PAL)
 */

#include <exec/types.h>
#include <exec/interrupts.h>
#include <exec/memory.h>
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
#include "../prefs/a314gui.h"

#define SERVICE_NAME "pitv"
#define WIDTH 320
#define DEPTH 6
#define COLOURS 16
#define KEY_ESC 0x45

/* Messages are a type byte, a length byte and that many bytes. Items are
   named by keys, "#<n>", which the service gives out as it lists them. */
/* Amiga -> Pi */
#define MSG_LIST 'L'    /* [key]: the libraries, or what is in a folder */
#define MSG_FIND 'Q'    /* text: find films, series and episodes */
#define MSG_HELLO 'H'   /* version, width, height, vblank rate, 2 buffer addresses */
#define MSG_PLAY 'P'    /* key */
#define MSG_FRAME 'F'   /* buffer: fill that buffer */
#define MSG_STOP 'X'    /* stop playing (answered with MSG_END) */
#define MSG_GET 'G'     /* the settings (answered with MSG_SETTINGS) */
#define MSG_SETTINGS 'C' /* server TAB user TAB password: new settings */
/* Pi -> Amiga */
#define MSG_ENTRY 'I'   /* kind ('F' folder, 'V' video), key.w, name */
#define MSG_DONE 'D'    /* count.w: the end of a list */
#define MSG_SHOW 'S'    /* 16 colours: the buffer is filled */
#define MSG_NONE 'N'    /* nothing to show this time */
#define MSG_END 'E'     /* playing has ended: nothing more will be written */
#define MSG_TEXT 'T'    /* a message for the user (e.g. an error) */
/* MSG_SETTINGS: server TAB user (from the Pi: no password) */
#define MSG_SAVED 'K'   /* 1: the new settings were saved, 0: not */

#define PROTOCOL_VERSION 3
#define NBUF 3          /* on show, ready, being filled */

#define MAX_ENTRIES 1000
#define NAME_LEN 64
#define MAX_DEPTH 12
#define POOL_BLOCK 4096

struct VBlankData {
	struct Task *task;
	ULONG signal;
};

extern void VBlankServer(void);

struct IntuitionBase *IntuitionBase;
struct GfxBase *GfxBase;
struct Library *A314Base;

/* The connection to the service */
static struct MsgPort *mp;
static struct A314_IORequest *cmsg, *rmsg, *wmsg;
static ULONG socket;
static UBYTE arbuf[256], awbuf[256];
static BOOL pending_read, pending_write, stream_closed;
static UBYTE inbuf[512];        /* the stream from the Pi, until whole messages are in */
static int inlen;
static char message[256];       /* the last message from the Pi */

/* Playing */
static struct Screen *screen;
static struct Window *window;
static UBYTE *buffers[NBUF];
static int height;
static int shown;               /* the buffer on show */
static int filling;             /* the buffer the Pi is filling, or -1 */
static ULONG free_from[NBUF];   /* the vertical blank from which a buffer that
				   was on show is hidden, and can be filled */
static ULONG vblanks;
static ULONG plane_size;
static BOOL playing, waiting_frame, ended;
/* Buffers with a frame (and its colours) waiting to be shown, in order */
static int nready, ready_buf[NBUF - 1];
static UBYTE ready_colours[NBUF - 1][2 * COLOURS];
static struct VBlankData vblank_data;
static struct Interrupt vblank_interrupt;
static ULONG frames_shown;

/* The browser */
#define ID_PLACE 1
#define ID_LIST 2
#define ID_FIND 3
#define ID_BACK 4
#define ID_PLAY 5
#define ID_STATUS 6
#define ID_SERVER 7

/* The settings window */
#define ID_S_SERVER 1
#define ID_S_USER 2
#define ID_S_PASS 3
#define ID_S_SAVE 4
#define ID_S_CANCEL 5
#define ID_S_STATUS 6

static const struct GuiItem settings_items[] = {
	{ GUI_STRING, ID_S_SERVER, 10, 0, 40, 1, "_Server", 100 },
	{ GUI_STRING, ID_S_USER, 10, 1, 40, 1, "_User", 60 },
	{ GUI_STRING, ID_S_PASS, 10, 2, 40, 1, "Pass_word", 60 },
	{ GUI_BUTTON, ID_S_SAVE, 0, 3, 14, 1, "Sa_ve", 0 },
	{ GUI_BUTTON, ID_S_CANCEL, 36, 3, 14, 1, "_Cancel", 0 },
	{ GUI_TEXT, ID_S_STATUS, 0, 4, 50, 1, NULL, 0 },
};

static struct Gui *settings_gui;
static char settings[256];      /* server TAB user, from the Pi */
static int saved = -1;          /* the answer to new settings */

/* The list's height is set for the Workbench screen (LIST_ROWS on a tall
   one, less on a 200 or 256 line one) */
#define LIST_ROWS 14
static struct GuiItem items[] = {
	{ GUI_LABEL, ID_PLACE, 0, 0, 56, 1, NULL, 0 },
	{ GUI_LIST, ID_LIST, 0, 1, 56, LIST_ROWS, NULL, 0 },
	{ GUI_STRING, ID_FIND, 6, 1 + LIST_ROWS, 50, 1, "_Find", 40 },
	{ GUI_BUTTON, ID_BACK, 0, 2 + LIST_ROWS, 14, 1, "_Back", 0 },
	{ GUI_BUTTON, ID_PLAY, 42, 2 + LIST_ROWS, 14, 1, "_Play", 0 },
	{ GUI_TEXT, ID_STATUS, 0, 3 + LIST_ROWS, 56, 1, NULL, 0 },
	{ GUI_BUTTON, ID_SERVER, 21, 2 + LIST_ROWS, 14, 1, "_Server...", 0 },
};

static void fit_window(void)
{
	struct Screen wb;
	int rows = LIST_ROWS, i;
	if (GetScreenData((APTR)&wb, sizeof(wb), WBENCHSCREEN, NULL) && wb.Height < 400)
		rows = wb.Height < 256 ? 6 : 8;
	items[1].h = rows;
	for (i = 2; i < 7; i++)
		items[i].y = (i == 2 ? 1 : i == 5 ? 3 : 2) + rows;
}

static struct Gui *gui;

struct Block {
	struct Block *next;
	int used;
	char text[POOL_BLOCK];
};

static struct Block *pool;      /* the names of the entries listed */
static const char **lines;      /* what the list shows */
static UWORD *keys;
static UBYTE *kinds;
static int nentries, selected = -1;
static BOOL loading;

struct Place {
	UWORD key;                  /* 0: the libraries */
	char name[40];
	int line;                   /* the line chosen in it */
};

static struct Place path[MAX_DEPTH];
static int depth;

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

static BOOL same_word(const char *a, const char *b)
{
	while (*a && *b) {
		char x = *a++, y = *b++;
		if (x >= 'a' && x <= 'z')
			x -= 32;
		if (y >= 'a' && y <= 'z')
			y -= 32;
		if (x != y)
			return FALSE;
	}
	return !*a && !*b;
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

/* Sends a message and waits for the write (only one write may be under
   way: a second one resets the stream) */
static BOOL send_msg(UBYTE kind, const void *payload, int length)
{
	if (stream_closed)
		return FALSE;
	if (pending_write) {
		WaitIO((struct IORequest *)wmsg);
		pending_write = FALSE;
	}
	awbuf[0] = kind;
	awbuf[1] = length;
	if (length)
		memcpy(&awbuf[2], payload, length);
	if (do_cmd(wmsg, A314_WRITE, awbuf, 2 + length) != A314_WRITE_OK) {
		stream_closed = TRUE;
		return FALSE;
	}
	return TRUE;
}

static void put_long(UBYTE *p, ULONG v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

/* --- The list of entries --- */

static void clear_entries(void)
{
	while (pool) {
		struct Block *next = pool->next;
		FreeMem(pool, sizeof(struct Block));
		pool = next;
	}
	nentries = 0;
	selected = -1;
}

static char *pool_text(int length)
{
	char *p;
	if (!pool || pool->used + length > POOL_BLOCK) {
		struct Block *b = AllocMem(sizeof(struct Block), MEMF_ANY);
		if (!b)
			return NULL;
		b->next = pool;
		b->used = 0;
		pool = b;
	}
	p = pool->text + pool->used;
	pool->used += length;
	return p;
}

static void add_entry(UBYTE *payload, int length)
{
	int n = length - 3;
	char *text;
	if (n < 0 || nentries >= MAX_ENTRIES)
		return;
	if (n > NAME_LEN)
		n = NAME_LEN;
	text = pool_text(n + 3);
	if (!text)
		return;
	memcpy(text, payload + 3, n);
	text[n] = 0;
	if (payload[0] == 'F')
		strcpy(text + n, " \273");    /* a folder: the name and a right guillemet */
	kinds[nentries] = payload[0];
	keys[nentries] = (payload[1] << 8) | payload[2];
	lines[nentries] = text;
	nentries++;
}

static void set_status(const char *text)
{
	if (gui)
		gui_set_text(gui, ID_STATUS, text);
}

static void show_place(void)
{
	char text[120];
	int i;
	text[0] = 0;
	for (i = depth > 2 ? depth - 1 : 1; i <= depth; i++) {
		if (text[0])
			strcat(text, " \273 ");
		strcat(text, path[i].name);
	}
	if (!text[0])
		strcpy(text, "Libraries");
	gui_set_text(gui, ID_PLACE, text);
}

static void list_done(int count)
{
	char text[60];
	loading = FALSE;
	selected = path[depth].line < nentries ? path[depth].line : -1;
	gui_set_list(gui, ID_LIST, lines, nentries, selected);
	gui_disable(gui, ID_PLAY, selected < 0 || kinds[selected] != 'V');
	if (message[0]) {
		set_status(message);
		message[0] = 0;
	} else {
		sprintf(text, nentries == 1 ? "%d entry" : "%d entries", nentries);
		if (count > nentries)
			sprintf(text + strlen(text), " (of %d: use Find)", count);
		set_status(text);
	}
	show_place();
}

/* Asks for the list of a place (the top of the path) */
static void load_place(void)
{
	char ref[8];
	clear_entries();
	gui_set_list(gui, ID_LIST, NULL, 0, -1);
	gui_disable(gui, ID_PLAY, TRUE);
	set_status("Asking the Pi...");
	loading = TRUE;
	if (path[depth].key) {
		sprintf(ref, "#%u", path[depth].key);
		send_msg(MSG_LIST, ref, strlen(ref));
	} else
		send_msg(MSG_LIST, NULL, 0);
}

/* --- Playing --- */

/* Asks the Pi to fill a buffer, if one is free: not on show, not waiting
   to be shown, and hidden since a vertical blank */
static void request_frame(void)
{
	int i, k;
	if (ended || stream_closed || waiting_frame || pending_write || nready >= NBUF - 1)
		return;
	for (i = 0; i < NBUF; i++) {
		if (i == shown || free_from[i] > vblanks)
			continue;
		for (k = 0; k < nready && ready_buf[k] != i; k++)
			;
		if (k == nready)
			break;
	}
	if (i == NBUF)
		return;
	filling = i;
	awbuf[0] = MSG_FRAME;
	awbuf[1] = 1;
	awbuf[2] = i;
	start_cmd(wmsg, A314_WRITE, awbuf, 3);
	pending_write = TRUE;
	waiting_frame = TRUE;
}

static void show(int buf, UBYTE *colours)
{
	UBYTE *b = buffers[buf];
	UWORD *ct = (UWORD *)screen->ViewPort.ColorMap->ColorTable;
	int i;

	for (i = 0; i < COLOURS; i++)
		ct[i] = (colours[2 * i] << 8) | colours[2 * i + 1];
	for (i = 0; i < DEPTH; i++)
		screen->BitMap.Planes[i] = b + i * plane_size;
	MakeScreen(screen);
	RethinkDisplay();
	/* The one that was on show is hidden from the next vertical blank */
	free_from[shown] = vblanks + 1;
	shown = buf;
	frames_shown++;
}

static void handle_message(UBYTE kind, UBYTE *payload, int length)
{
	switch (kind) {
	case MSG_SHOW:
		/* Shown in its turn, on the vertical blank */
		if (playing && length >= 2 * COLOURS && filling >= 0 && nready < NBUF - 1) {
			memcpy(ready_colours[nready], payload, 2 * COLOURS);
			ready_buf[nready++] = filling;
		}
		filling = -1;
		waiting_frame = FALSE;
		break;
	case MSG_NONE:
		filling = -1;
		waiting_frame = FALSE;
		break;
	case MSG_END:
		/* The Pi sends this only when it isn't writing a frame: it
		   answers any request, and nothing more will be written */
		ended = TRUE;
		waiting_frame = FALSE;
		break;
	case MSG_SETTINGS:
		memcpy(settings, payload, length);
		settings[length] = 0;
		break;
	case MSG_SAVED:
		saved = length ? payload[0] : 0;
		break;
	case MSG_TEXT:
		memcpy(message, payload, length);
		message[length] = 0;
		if (settings_gui) {
			gui_set_text(settings_gui, ID_S_STATUS, message);
			message[0] = 0;
		} else if (!gui) {
			say("%s\n", message);
			message[0] = 0;         /* said: not again at the end */
		} else if (!playing && !loading) {
			set_status(message);
			message[0] = 0;
		}
		break;
	case MSG_ENTRY:
		if (loading)
			add_entry(payload, length);
		break;
	case MSG_DONE:
		if (loading && length >= 2)
			list_done((payload[0] << 8) | payload[1]);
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

static void handle_port(void)
{
	struct Message *msg;
	while ((msg = GetMsg(mp))) {
		if (msg == (struct Message *)rmsg)
			handle_read();
		else if (msg == (struct Message *)wmsg) {
			pending_write = FALSE;
			if (wmsg->a314_Request.io_Error != A314_WRITE_OK)
				stream_closed = TRUE;
		}
	}
}

static BOOL open_display(void)
{
	static struct BitMap bm;
	struct NewScreen ns;
	struct NewWindow nw;
	int i;

	height = (GfxBase->DisplayFlags & PAL) ? 256 : 200;
	plane_size = (WIDTH / 8) * height;
	for (i = 0; i < NBUF; i++) {
		buffers[i] = AllocMem(plane_size * DEPTH, MEMF_A314 | MEMF_CHIP | MEMF_CLEAR);
		if (!buffers[i]) {
			strcpy(message, "Not enough A314 chip memory (PiTV needs the trapdoor A314 as chip memory)");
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
		strcpy(message, "Unable to open the screen");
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
		strcpy(message, "Unable to open the window");
		return FALSE;
	}
	return TRUE;
}

/* Frees the display; the buffers only if the Pi can't be writing into them */
static void close_display(void)
{
	int i;
	if (window)
		CloseWindow(window);
	window = NULL;
	if (screen)
		CloseScreen(screen);
	screen = NULL;
	if (waiting_frame && !stream_closed) {
		strcpy(message, "The Pi didn't answer: PiTV leaves its buffers allocated to be safe");
		for (i = 0; i < NBUF; i++)
			buffers[i] = NULL;
		return;
	}
	for (i = 0; i < NBUF; i++)
		if (buffers[i]) {
			FreeMem(buffers[i], plane_size * DEPTH);
			buffers[i] = NULL;
		}
}

/* Plays an item ("#<key>" or a Jellyfin id) on the HAM screen until it
   ends, or the user stops it */
static void play(const char *ref, int every)
{
	UBYTE hello[7 + 4 * NBUF];
	int i;
	BYTE vblank_bit;
	ULONG next_swap = 0, started_at = 0, rate, sigs;
	BOOL quit = FALSE;

	message[0] = 0;
	frames_shown = 0;
	ended = waiting_frame = FALSE;
	vblanks = 0;
	if (!open_display()) {
		close_display();
		return;
	}
	rate = (GfxBase->DisplayFlags & PAL) ? 50 : 60;
	hello[0] = PROTOCOL_VERSION;
	hello[1] = WIDTH >> 8;
	hello[2] = WIDTH & 255;
	hello[3] = height >> 8;
	hello[4] = height & 255;
	hello[5] = 0;
	hello[6] = rate;
	for (i = 0; i < NBUF; i++)
		put_long(&hello[7 + 4 * i], TranslateAddressA314(buffers[i]));
	if (!send_msg(MSG_HELLO, hello, sizeof(hello)) || !send_msg(MSG_PLAY, ref, strlen(ref))) {
		strcpy(message, "The pitv service on the Pi ended the connection");
		close_display();
		return;
	}
	shown = 0;              /* buffer 0 is on show (blank) */
	filling = -1;
	nready = 0;
	for (i = 0; i < NBUF; i++)
		free_from[i] = 0;
	playing = TRUE;

	vblank_bit = AllocSignal(-1);
	if (vblank_bit >= 0) {
		vblank_data.task = FindTask(NULL);
		vblank_data.signal = 1L << vblank_bit;
		vblank_interrupt.is_Node.ln_Type = NT_INTERRUPT;
		vblank_interrupt.is_Node.ln_Pri = -60;
		vblank_interrupt.is_Node.ln_Name = "PiTV vblank";
		vblank_interrupt.is_Data = (APTR)&vblank_data;
		vblank_interrupt.is_Code = VBlankServer;
		AddIntServer(INTB_VERTB, &vblank_interrupt);
	} else
		quit = TRUE;
	sigs = (1L << mp->mp_SigBit) | (1L << window->UserPort->mp_SigBit) | SIGBREAKF_CTRL_C;
	if (vblank_bit >= 0)
		sigs |= 1L << vblank_bit;

	while (!quit && !stream_closed && !ended) {
		ULONG sig = Wait(sigs);
		struct IntuiMessage *im;

		if (vblank_bit >= 0 && (sig & (1L << vblank_bit))) {
			vblanks++;
			/* Frames change every "every" vertical blanks exactly: the
			   swap is made on the vertical blank, if the hidden buffer
			   has its frame (if not, as soon as it has, and the beat
			   starts again from there) */
			if (nready > 0 && vblanks >= next_swap) {
				int k;
				show(ready_buf[0], ready_colours[0]);
				for (k = 1; k < nready; k++) {
					ready_buf[k - 1] = ready_buf[k];
					memcpy(ready_colours[k - 1], ready_colours[k], 2 * COLOURS);
				}
				nready--;
				next_swap = (vblanks == next_swap ? next_swap : vblanks) + every;
			}
			if (!started_at)
				started_at = vblanks;
			request_frame();
		}
		if (sig & (1L << mp->mp_SigBit)) {
			handle_port();
			if (playing)
				request_frame();
		}
		while ((im = (struct IntuiMessage *)GetMsg(window->UserPort))) {
			if (im->Class == RAWKEY && im->Code == KEY_ESC)
				quit = TRUE;
			ReplyMsg((struct Message *)im);
		}
		if (sig & SIGBREAKF_CTRL_C)
			quit = TRUE;
	}

	if (vblank_bit >= 0) {
		RemIntServer(INTB_VERTB, &vblank_interrupt);
		FreeSignal(vblank_bit);
	}

	/* Stopped by the user: the Pi stops, and answers with the end once it
	   isn't writing; wait for that (3 seconds at most) */
	if (!ended && !stream_closed && send_msg(MSG_STOP, NULL, 0)) {
		int waited = 0;
		while (!ended && !stream_closed && waited < 150) {
			Delay(1);
			waited++;
			handle_port();
		}
	}
	playing = FALSE;

	if (!gui && frames_shown && vblanks > started_at)
		say("%lu frames in %lu vertical blanks (%lu.%lu frames a second)\n",
			frames_shown, vblanks - started_at,
			frames_shown * rate / (vblanks - started_at),
			frames_shown * rate * 10 / (vblanks - started_at) % 10);
	close_display();
}

/* --- The browser --- */

#define RAW_UP 0x4c
#define RAW_DOWN 0x4d
#define RAW_RIGHT 0x4e
#define RAW_LEFT 0x4f

static void select_line(int line)
{
	if (line < 0 || line >= nentries || loading)
		return;
	selected = line;
	gui_set_list(gui, ID_LIST, lines, nentries, selected);
	gui_disable(gui, ID_PLAY, kinds[line] != 'V');
	set_status(lines[line]);
}

static void go_back(void)
{
	if (depth > 0 && !loading) {
		depth--;
		load_place();
	}
}

static void choose(int line, int every)
{
	char ref[8];
	if (line < 0 || line >= nentries || loading)
		return;
	if (kinds[line] == 'F') {
		if (depth + 1 >= MAX_DEPTH)
			return;
		path[depth].line = line;
		depth++;
		path[depth].key = keys[line];
		path[depth].line = 0;
		strncpy(path[depth].name, lines[line], sizeof(path[depth].name) - 1);
		path[depth].name[sizeof(path[depth].name) - 1] = 0;
		if (strlen(path[depth].name) > 2)
			path[depth].name[strlen(path[depth].name) - 2] = 0;    /* the guillemet */
		load_place();
		return;
	}
	if (line != selected) {
		/* a first click selects; a second one (or Play) plays */
		selected = line;
		gui_disable(gui, ID_PLAY, FALSE);
		set_status(lines[line]);
		return;
	}
	path[depth].line = line;
	sprintf(ref, "#%u", keys[line]);
	set_status("Playing...");
	play(ref, every);
	set_status(message[0] ? message : lines[line]);
	message[0] = 0;
}

/* Waits for the Pi to answer (*flag changes), as long as 10 seconds */
static BOOL wait_answer(volatile int *flag, int unset)
{
	int waited = 0;
	while (*flag == unset && !stream_closed && waited < 500) {
		Delay(1);
		waited++;
		handle_port();
	}
	return *flag != unset;
}

/* The Jellyfin server and the account to use, which the Pi saves once
   the server accepts them; TRUE if they were changed */
static BOOL edit_settings(void)
{
	struct GuiEvent ev;
	BOOL done = FALSE, changed = FALSE;
	char *tab;

	settings_gui = gui_open("PiTV Server", settings_items,
		sizeof(settings_items) / sizeof(settings_items[0]), NULL);
	if (!settings_gui)
		return FALSE;
	settings[0] = 0;
	if (send_msg(MSG_GET, NULL, 0)) {
		int waited = 0;
		while (!settings[0] && !stream_closed && waited++ < 250) {
			Delay(1);
			handle_port();
		}
	}
	tab = strchr(settings, '\t');
	if (tab) {
		*tab = 0;
		gui_set_text(settings_gui, ID_S_SERVER, settings);
		gui_set_text(settings_gui, ID_S_USER, tab + 1);
	}
	gui_set_text(settings_gui, ID_S_STATUS, "The password is kept on the Pi");
	gui_activate(settings_gui, ID_S_SERVER);

	while (!done && !stream_closed) {
		ULONG sig = Wait(gui_signal(settings_gui) | (1L << mp->mp_SigBit));
		if (sig & (1L << mp->mp_SigBit))
			handle_port();
		while (gui_event(settings_gui, &ev)) {
			if (ev.type == GUI_EV_CLOSE || (ev.type == GUI_EV_GADGET && ev.id == ID_S_CANCEL))
				done = TRUE;
			else if (ev.type == GUI_EV_GADGET && ev.id == ID_S_SAVE) {
				char text[250];
				const char *server = gui_get_text(settings_gui, ID_S_SERVER);
				const char *user = gui_get_text(settings_gui, ID_S_USER);
				const char *pass = gui_get_text(settings_gui, ID_S_PASS);
				if (strlen(server) + strlen(user) + strlen(pass) + 2 >= sizeof(text))
					continue;
				sprintf(text, "%s\t%s\t%s", server, user, pass);
				gui_set_text(settings_gui, ID_S_STATUS, "Trying the server...");
				saved = -1;
				if (send_msg(MSG_SETTINGS, text, strlen(text)) && wait_answer(&saved, -1) && saved == 1) {
					changed = done = TRUE;
				}
			}
		}
	}
	gui_close(settings_gui);
	settings_gui = NULL;
	return changed;
}

static void browse(int every)
{
	struct GuiEvent ev;
	BOOL quit = FALSE;

	lines = AllocMem(MAX_ENTRIES * sizeof(char *), MEMF_ANY);
	keys = AllocMem(MAX_ENTRIES * sizeof(UWORD), MEMF_ANY);
	kinds = AllocMem(MAX_ENTRIES, MEMF_ANY);
	if (!lines || !keys || !kinds) {
		gui_message(NULL, "PiTV: not enough memory");
		goto out;
	}
	fit_window();
	gui = gui_open("PiTV", items, sizeof(items) / sizeof(items[0]), NULL);
	if (!gui) {
		gui_message(NULL, "PiTV: unable to open its window");
		goto out;
	}
	depth = 0;
	path[0].key = 0;
	path[0].line = 0;
	strcpy(path[0].name, "Libraries");
	load_place();

	while (!quit && !stream_closed) {
		ULONG sig = Wait(gui_signal(gui) | (1L << mp->mp_SigBit) | SIGBREAKF_CTRL_C);
		if (sig & (1L << mp->mp_SigBit))
			handle_port();
		while (gui_event(gui, &ev)) {
			if (ev.type == GUI_EV_CLOSE)
				quit = TRUE;
			else if (ev.type == GUI_EV_RAWKEY) {
				/* The keyboard: up and down choose, right opens, left goes back */
				switch (ev.value & 0xffff) {
				case RAW_UP:
					select_line(selected > 0 ? selected - 1 : 0);
					break;
				case RAW_DOWN:
					select_line(selected + 1 < nentries ? selected + 1 : selected);
					break;
				case RAW_RIGHT:
					if (selected >= 0 && kinds[selected] == 'F')
						choose(selected, every);
					break;
				case RAW_LEFT:
					go_back();
					break;
				}
			} else if (ev.type == GUI_EV_KEY && (ev.value == 13 || ev.value == 10)) {
				/* Return opens a folder or plays */
				if (selected >= 0)
					choose(selected, every);
			} else if (ev.type == GUI_EV_GADGET) {
				switch (ev.id) {
				case ID_LIST:
					choose(ev.value, every);
					break;
				case ID_PLAY:
					if (selected >= 0)
						choose(selected, every);
					break;
				case ID_BACK:
					go_back();
					break;
				case ID_SERVER:
					if (!loading && edit_settings()) {
						depth = 0;
						path[0].line = 0;
						load_place();
					}
					break;
				case ID_FIND: {
					const char *text = gui_get_text(gui, ID_FIND);
					if (text && text[0] && !loading && depth + 1 < MAX_DEPTH) {
						path[depth].line = selected >= 0 ? selected : 0;
						depth++;
						path[depth].key = 0;
						path[depth].line = 0;
						sprintf(path[depth].name, "Find: %.30s", text);
						clear_entries();
						gui_set_list(gui, ID_LIST, NULL, 0, -1);
						set_status("Asking the Pi...");
						loading = TRUE;
						send_msg(MSG_FIND, text, strlen(text));
					}
					break;
				}
				}
			}
		}
		if (sig & SIGBREAKF_CTRL_C)
			quit = TRUE;
	}
	if (stream_closed)
		gui_message(gui, message[0] ? message : "The pitv service on the Pi ended the connection");
out:
	if (gui)
		gui_close(gui);
	gui = NULL;
	clear_entries();
	if (kinds)
		FreeMem(kinds, MAX_ENTRIES);
	if (keys)
		FreeMem(keys, MAX_ENTRIES * sizeof(UWORD));
	if (lines)
		FreeMem(lines, MAX_ENTRIES * sizeof(char *));
}

int main(int argc, char **argv)
{
	int every = 2, rc = 0, i;
	char *item = NULL;

	for (i = 1; i < argc - 1; i++) {
		if (same_word(argv[i], "EVERY"))
			every = atoi(argv[i + 1]);
		if (same_word(argv[i], "PLAY"))
			item = argv[i + 1];
	}
	if (every < 1)
		every = 1;
	if (item && strlen(item) > 200)
		item = NULL;

	IntuitionBase = (struct IntuitionBase *)OpenLibrary("intuition.library", 0);
	GfxBase = (struct GfxBase *)OpenLibrary("graphics.library", 0);
	mp = CreatePort(NULL, 0);
	cmsg = (struct A314_IORequest *)CreateExtIO(mp, sizeof(struct A314_IORequest));
	if (!IntuitionBase || !GfxBase || !mp || !cmsg)
		return 20;
	if (OpenDevice(A314_NAME, 0, (struct IORequest *)cmsg, 0) != 0) {
		if (argc == 0)
			gui_message(NULL, "PiTV: unable to open a314.device");
		else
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
	if (do_cmd(cmsg, A314_CONNECT, (UBYTE *)SERVICE_NAME, strlen(SERVICE_NAME)) != A314_CONNECT_OK) {
		if (argc == 0)
			gui_message(NULL, "PiTV: unable to connect to the pitv service on the Pi");
		else
			say("Unable to connect to the pitv service on the Pi\n");
		rc = 20;
		goto out_device;
	}
	start_read();

	if (item) {
		play(item, every);
		if (message[0]) {
			say("%s\n", message);
			rc = 10;
		}
	} else
		browse(every);

	/* a314.device can't abort a request: after the reset, the pending
	   ones end by themselves */
	if (!stream_closed)
		do_cmd(cmsg, A314_RESET, NULL, 0);
	if (pending_read)
		WaitIO((struct IORequest *)rmsg);
	if (pending_write)
		WaitIO((struct IORequest *)wmsg);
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

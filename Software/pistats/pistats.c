/*
 * Copyright (c) 2026 Jeremy Bauer
 *
 * PiStats - shows the Raspberry Pi's statistics on the Amiga: the use of
 * each CPU core, of the memory and of the root file system's disk, and the
 * kernel version.
 *
 * Asks the "pistats" service on the Pi (pistats.py) for the statistics
 * every refresh interval: it sends one byte and gets one frame back, so
 * the Pi never sends anything unasked.
 *
 * The window is made by a314gui (gadtools.library on 2.04 and later), like
 * the other A314 tools. Only needs Kickstart/Workbench 1.3.
 *
 * Usage (Shell):  PiStats [REFRESH=<ms>] [TXT]
 *                 REFRESH in 500..30000, default 2000; TXT prints the
 *                 statistics once in the shell instead of opening a window.
 *                 (MUI and GT, of the earlier PiStats, are accepted and
 *                 ignored.)
 * From Workbench: the REFRESH ToolType.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <devices/timer.h>
#include <graphics/rastport.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <workbench/startup.h>
#include <workbench/workbench.h>
#include <libraries/dos.h>

#include <proto/alib.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/icon.h>
#include <proto/intuition.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../a314device/a314.h"
#include "../prefs/a314gui.h"

const char verstag[] = "$VER: PiStats 2.0 (05.12.2026)";

#define SERVICE_NAME	"pistats"
#define REQ_STATS	1
#define PROTO_VER	1

#define MAX_CORES	8
#define DEF_CORES	4	/* the window's cores until the Pi has said */

/* The answer: u32 body length, then the body (proto_ver, ncores, cpu[8],
   reserved u16[2], mem_total_kb, mem_avail_kb, disk_total_mb,
   disk_free_mb, kernel[64]) */
#define BODY_LEN	94
#define MAX_BODY	1024	/* a longer one is skipped */

#define MIN_REFRESH_MS	500
#define DEF_REFRESH_MS	2000
#define MAX_REFRESH_MS	30000
#define RETRY_MS	3000	/* between tries to connect */
#define STALL_MS	5000	/* an answer that takes longer: the connection is lost */
#define FIRST_WAIT_MS	3000	/* the window opens by then, statistics or not */
#define TXT_WAIT_S	8	/* TXT gives up after this */

/* Items and menu items */
#define ID_KERNEL	1
#define ID_MEM		2
#define ID_MEM_TEXT	3
#define ID_DISK		4
#define ID_DISK_TEXT	5
#define ID_REFRESH	6
#define ID_MSG		7
#define ID_QUIT		8
#define ID_CPU		10	/* 10..17: the cores' bars */
#define ID_CPU_TEXT	20	/* 20..27: their percentages */

struct IntuitionBase *IntuitionBase = NULL;
struct GfxBase *GfxBase = NULL;
struct Library *IconBase = NULL;

/* Set by the startup code when started from Workbench */
extern struct WBStartup *_WBenchMsg;

struct Stats
{
	int ncores;
	UBYTE cpu[MAX_CORES];
	ULONG mem_total_kb, mem_avail_kb;
	ULONG disk_total_mb, disk_free_mb;
	char kernel[64];
};

static struct Stats stats;
static BOOL have_stats = FALSE;

/* ---------------------------------------------------------------------- */
/* The connection to the Pi                                               */

static struct MsgPort *mp = NULL;
static struct A314_IORequest *cmsg = NULL, *rmsg = NULL, *wmsg = NULL, *xmsg = NULL;
static BOOL a314_open = FALSE, connected = FALSE;
static BOOL pending_connect = FALSE, pending_read = FALSE, pending_write = FALSE;
static BOOL awaiting = FALSE;	/* a request has had no answer yet */
static ULONG socket;
static int socket_seq = 0;
static UBYTE arbuf[256];
static UBYTE request = REQ_STATS;
static UBYTE frame[4 + MAX_BODY];
static ULONG frame_have = 0;
static char conn_msg[64] = "";

static struct MsgPort *tport = NULL;
static struct timerequest *treq = NULL;
static BOOL timer_open = FALSE, timer_pending = FALSE;

static ULONG get32(const UBYTE *p)
{
	return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) | ((ULONG)p[2] << 8) | p[3];
}

static void start_a314_cmd(struct A314_IORequest *ior, UWORD command, char *buffer, int length)
{
	ior->a314_Request.io_Command = command;
	ior->a314_Request.io_Error = 0;
	ior->a314_Socket = socket;
	ior->a314_Buffer = (STRPTR)buffer;
	ior->a314_Length = length;
	SendIO((struct IORequest *)ior);
}

static void start_read(void)
{
	start_a314_cmd(rmsg, A314_READ, (char *)arbuf, 255);
	pending_read = TRUE;
}

/* The device answers when the Pi does, so this doesn't wait */
static void start_connect(void)
{
	socket = ((ULONG)time(NULL) << 4) + (socket_seq++ & 15);
	start_a314_cmd(cmsg, A314_CONNECT, SERVICE_NAME, strlen(SERVICE_NAME));
	pending_connect = TRUE;
}

static void send_request(void)
{
	if (!connected || pending_write)
		return;
	start_a314_cmd(wmsg, A314_WRITE, (char *)&request, 1);
	pending_write = TRUE;
	awaiting = TRUE;
}

/* Closes the connection and waits for the device to return every request.
   A reset makes the device return them at once. */
static void disconnect(void)
{
	if (!connected && !pending_connect && !pending_read && !pending_write)
		return;
	xmsg->a314_Request.io_Command = A314_RESET;
	xmsg->a314_Socket = socket;
	DoIO((struct IORequest *)xmsg);
	if (pending_connect)
		WaitIO((struct IORequest *)cmsg);
	if (pending_read)
		WaitIO((struct IORequest *)rmsg);
	if (pending_write)
		WaitIO((struct IORequest *)wmsg);
	pending_connect = pending_read = pending_write = FALSE;
	connected = awaiting = FALSE;
	frame_have = 0;
}

/* A frame is complete: its body follows the length */
static void take_frame(const UBYTE *body, ULONG len)
{
	int i;

	if (len < BODY_LEN || body[0] != PROTO_VER)
		return;
	stats.ncores = body[1] < 1 ? 1 : body[1] > MAX_CORES ? MAX_CORES : body[1];
	for (i = 0; i < MAX_CORES; i++)
		stats.cpu[i] = body[2 + i] > 100 ? 100 : body[2 + i];
	stats.mem_total_kb = get32(body + 14);
	stats.mem_avail_kb = get32(body + 18);
	stats.disk_total_mb = get32(body + 22);
	stats.disk_free_mb = get32(body + 26);
	memcpy(stats.kernel, body + 30, 63);
	stats.kernel[63] = 0;
	have_stats = TRUE;
}

/* Bytes read: gathered into frames. TRUE when a frame was completed. */
static BOOL take_bytes(const UBYTE *p, int n)
{
	BOOL done = FALSE;
	while (n > 0)
	{
		ULONG want = 4, take;
		if (frame_have >= 4)
		{
			ULONG len = get32(frame);
			want = 4 + (len > MAX_BODY ? MAX_BODY : len);
		}
		take = want - frame_have;
		if (take > (ULONG)n)
			take = n;
		memcpy(frame + frame_have, p, take);
		frame_have += take;
		p += take;
		n -= take;
		if (frame_have == want && want > 4)
		{
			take_frame(frame + 4, want - 4);
			frame_have = 0;
			awaiting = FALSE;
			done = TRUE;
		}
		else if (frame_have == 4 && get32(frame) == 0)
			frame_have = 0;
	}
	return done;
}

/* Handles what came back from a314.device. TRUE when new statistics came. */
static BOOL handle_a314_port(void)
{
	struct Message *m;
	BOOL lost = FALSE, got = FALSE;

	while ((m = GetMsg(mp)) != NULL)
	{
		if (m == (struct Message *)cmsg)
		{
			BYTE err = cmsg->a314_Request.io_Error;
			pending_connect = FALSE;
			if (err != A314_CONNECT_OK)
			{
				strcpy(conn_msg, err == A314_CONNECT_UNKNOWN_SERVICE ?
					"The Pi has no pistats service" :
					"Cannot connect to the Pi");
				continue;
			}
			connected = TRUE;
			frame_have = 0;
			conn_msg[0] = 0;
			start_read();
			send_request();
		}
		else if (m == (struct Message *)wmsg)
		{
			pending_write = FALSE;
			if (wmsg->a314_Request.io_Error != A314_WRITE_OK && connected)
				lost = TRUE;
		}
		else if (m == (struct Message *)rmsg)
		{
			pending_read = FALSE;
			if (rmsg->a314_Request.io_Error != A314_READ_OK)
			{
				if (connected)
					lost = TRUE;
				continue;
			}
			if (take_bytes(arbuf, rmsg->a314_Length))
				got = TRUE;
			if (connected && !lost)
				start_read();
		}
	}

	if (lost)
	{
		disconnect();
		strcpy(conn_msg, "Lost the connection - trying again");
	}
	return got;
}

static void start_timer(ULONG ms)
{
	treq->tr_node.io_Command = TR_ADDREQUEST;
	treq->tr_time.tv_secs = ms / 1000;
	treq->tr_time.tv_micro = (ms % 1000) * 1000;
	SendIO((struct IORequest *)treq);
	timer_pending = TRUE;
}

static void stop_timer(void)
{
	if (timer_pending)
	{
		AbortIO((struct IORequest *)treq);
		WaitIO((struct IORequest *)treq);
		timer_pending = FALSE;
	}
	/* The aborted request's signal must not look like the next one's */
	SetSignal(0, 1L << tport->mp_SigBit);
}

/* ---------------------------------------------------------------------- */
/* The window                                                             */

static const char *refresh_labels[] = { "0.5 s", "1 s", "2 s", "5 s", "10 s", "30 s", NULL };
static const ULONG refresh_values[] = { 500, 1000, 2000, 5000, 10000, 30000 };
#define NREFRESH 6

static ULONG refresh_ms = DEF_REFRESH_MS;

static struct Gui *gui = NULL;
static int shown_cores = 0;
static struct GuiItem items[2 * MAX_CORES + 8];
static int nitems;
static char cpu_labels[MAX_CORES][8];
static char cpu_text[MAX_CORES][8];
static char mem_text[32], disk_text[32], msg_text[64];
static int bar_shown[MAX_CORES + 2];	/* filled width; -1: not drawn yet */
static UBYTE fill_pen = 3, back_pen = 0;
static BOOL quit = FALSE;

static const struct GuiMenu menus[] =
{
	{ GUI_MENU_TITLE, 0, 0, "Project" },
	{ GUI_MENU_ITEM, 'Q', ID_QUIT, "Quit" },
	{ GUI_MENU_END, 0, 0, NULL }
};

static void add_item(UWORD kind, UWORD id, int x, int y, int w, const char *label)
{
	struct GuiItem *it = &items[nitems++];
	it->kind = kind;
	it->id = id;
	it->x = x;
	it->y = y;
	it->w = w;
	it->h = 0;
	it->label = label;
	it->max = 0;
}

static int refresh_choice(void)
{
	int i;
	for (i = 0; i < NREFRESH - 1 && refresh_values[i] < refresh_ms; i++)
		;
	return i;
}

/* A bar of a fraction (n of total); only the part that changed is drawn */
static void draw_bar(int bar, UWORD id, ULONG n, ULONG total)
{
	struct RastPort *rp = gui_window(gui)->RPort;
	int x, y, w, h, fw;

	gui_area(gui, id, &x, &y, &w, &h);
	if (w <= 0 || h <= 0)
		return;
	while (total > 0x10000)		/* keep n * w within 32 bits */
	{
		total >>= 4;
		n >>= 4;
	}
	fw = total ? (int)(n * w / total) : 0;
	if (fw > w)
		fw = w;
	if (bar_shown[bar] < 0)
	{
		SetAPen(rp, back_pen);
		RectFill(rp, x, y, x + w - 1, y + h - 1);
		bar_shown[bar] = 0;
	}
	if (fw > bar_shown[bar])
	{
		SetAPen(rp, fill_pen);
		RectFill(rp, x + bar_shown[bar], y, x + fw - 1, y + h - 1);
	}
	else if (fw < bar_shown[bar])
	{
		SetAPen(rp, back_pen);
		RectFill(rp, x + fw, y, x + bar_shown[bar] - 1, y + h - 1);
	}
	bar_shown[bar] = fw;
}

/* used of total, in GB with a decimal from 1 GB on, else in MB */
static void amount(char *s, ULONG used_mb, ULONG total_mb)
{
	if (total_mb >= 1024)
		sprintf(s, "%lu.%lu / %lu.%lu GB", used_mb / 1024, used_mb % 1024 * 10 / 1024,
			total_mb / 1024, total_mb % 1024 * 10 / 1024);
	else
		sprintf(s, "%lu / %lu MB", used_mb, total_mb);
}

static void show_stats(void)
{
	int i;
	ULONG used;

	if (!gui || !have_stats)
		return;
	gui_set_text(gui, ID_KERNEL, stats.kernel);
	for (i = 0; i < shown_cores && i < stats.ncores; i++)
	{
		sprintf(cpu_text[i], "%d%%", (int)stats.cpu[i]);
		gui_set_text(gui, ID_CPU_TEXT + i, cpu_text[i]);
		draw_bar(i, ID_CPU + i, stats.cpu[i], 100);
	}
	used = stats.mem_total_kb - (stats.mem_avail_kb < stats.mem_total_kb ? stats.mem_avail_kb : stats.mem_total_kb);
	amount(mem_text, used / 1024, stats.mem_total_kb / 1024);
	gui_set_text(gui, ID_MEM_TEXT, mem_text);
	draw_bar(MAX_CORES, ID_MEM, used, stats.mem_total_kb);
	used = stats.disk_total_mb - (stats.disk_free_mb < stats.disk_total_mb ? stats.disk_free_mb : stats.disk_total_mb);
	amount(disk_text, used, stats.disk_total_mb);
	gui_set_text(gui, ID_DISK_TEXT, disk_text);
	draw_bar(MAX_CORES + 1, ID_DISK, used, stats.disk_total_mb);
}

static void show_msg(void)
{
	if (gui && strcmp(msg_text, conn_msg) != 0)
	{
		strcpy(msg_text, conn_msg);
		gui_set_text(gui, ID_MSG, msg_text);
	}
}

/* The screen's own pens for the bars (2.04 and later) */
static void get_pens(void)
{
	struct Screen *scr = gui_window(gui)->WScreen;
	if (IntuitionBase->LibNode.lib_Version >= 36)
	{
		struct DrawInfo *dri = GetScreenDrawInfo(scr);
		if (dri)
		{
			fill_pen = dri->dri_Pens[FILLPEN];
			back_pen = dri->dri_Pens[BACKGROUNDPEN];
			FreeScreenDrawInfo(scr, dri);
		}
	}
}

/* Opens the window with a bar for each of n cores (again, when the Pi
   turns out to have another number) */
static BOOL open_window(int n)
{
	int i, y;

	gui_close(gui);
	gui = NULL;
	nitems = 0;
	add_item(GUI_TEXT, ID_KERNEL, 8, 0, 37, "Kernel");
	for (i = 0; i < n; i++)
	{
		sprintf(cpu_labels[i], "CPU %d", i + 1);
		cpu_text[i][0] = 0;
		add_item(GUI_AREA, ID_CPU + i, 8, 1 + i, 20, cpu_labels[i]);
		add_item(GUI_TEXT, ID_CPU_TEXT + i, 29, 1 + i, 16, NULL);
	}
	y = 1 + n;
	add_item(GUI_AREA, ID_MEM, 8, y, 20, "Memory");
	add_item(GUI_TEXT, ID_MEM_TEXT, 29, y, 16, NULL);
	add_item(GUI_AREA, ID_DISK, 8, y + 1, 20, "Disk");
	add_item(GUI_TEXT, ID_DISK_TEXT, 29, y + 1, 16, NULL);
	add_item(GUI_CYCLE, ID_REFRESH, 8, y + 3, 12, "_Refresh");
	add_item(GUI_TEXT, ID_MSG, 0, y + 4, 45, NULL);
	mem_text[0] = disk_text[0] = msg_text[0] = 0;

	gui = gui_open("PiStats", items, nitems, menus);
	if (!gui)
		return FALSE;
	shown_cores = n;
	for (i = 0; i < MAX_CORES + 2; i++)
		bar_shown[i] = -1;
	gui_set_cycle(gui, ID_REFRESH, refresh_labels, NREFRESH, refresh_choice());
	get_pens();
	return TRUE;
}

/* ---------------------------------------------------------------------- */
/* Arguments                                                              */

static BOOL txt_mode = FALSE;

static BOOL is_word(const char *s, const char *w)
{
	while (*w)
		if ((*s++ | 0x20) != (*w++ | 0x20))
			return FALSE;
	return *s == 0 || *s == '=';
}

static void set_refresh(const char *s)
{
	long ms = atol(s);
	refresh_ms = ms < MIN_REFRESH_MS ? MIN_REFRESH_MS : ms > MAX_REFRESH_MS ? MAX_REFRESH_MS : ms;
}

/* From the shell: REFRESH=<ms>, REFRESH <ms> and TXT (MUI and GT, of the
   earlier PiStats, are ignored). From Workbench: the REFRESH ToolType. */
static void read_args(int argc, char **argv)
{
	int i;

	if (!_WBenchMsg)
	{
		for (i = 1; i < argc; i++)
		{
			if (is_word(argv[i], "REFRESH"))
			{
				const char *v = strchr(argv[i], '=');
				if (v)
					set_refresh(v + 1);
				else if (i + 1 < argc)
					set_refresh(argv[++i]);
			}
			else if (is_word(argv[i], "TXT"))
				txt_mode = TRUE;
		}
		return;
	}

	IconBase = OpenLibrary((STRPTR)"icon.library", 33);
	if (IconBase)
	{
		struct WBArg *arg = &_WBenchMsg->sm_ArgList[_WBenchMsg->sm_NumArgs - 1];
		BPTR old = CurrentDir(arg->wa_Lock);
		struct DiskObject *dob = GetDiskObject((STRPTR)arg->wa_Name);
		if (dob)
		{
			char *v = (char *)FindToolType((STRPTR *)dob->do_ToolTypes, (STRPTR)"REFRESH");
			if (v)
				set_refresh(v);
			FreeDiskObject(dob);
		}
		CurrentDir(old);
		CloseLibrary(IconBase);
		IconBase = NULL;
	}
}

/* ---------------------------------------------------------------------- */

/* Shows a message in the shell, or in a requester when started from
   Workbench (where there is no shell) */
static void report(const char *text)
{
	if (!_WBenchMsg || !IntuitionBase)
		printf("%s\n", text);
	else
		gui_message(gui, text);
}

/* TXT: the statistics once, in the shell. The CPU use is that since the
   request before, and the first request comes straight after connecting,
   so a second one is made a second later, and its answer is shown (the
   first, if the second doesn't come). */
static int txt_main(void)
{
	ULONG portsig = 1L << mp->mp_SigBit, tsig = 1L << tport->mp_SigBit;
	int i, answers = 0;
	BOOL asked_again = FALSE;

	start_connect();
	start_timer(TXT_WAIT_S * 1000);
	while (answers < 2 && (pending_connect || connected))
	{
		ULONG sig = Wait(portsig | tsig | SIGBREAKF_CTRL_C);
		if ((sig & portsig) && handle_a314_port() && ++answers == 1)
		{
			stop_timer();
			start_timer(1000);
		}
		if ((sig & tsig) && timer_pending && CheckIO((struct IORequest *)treq))
		{
			WaitIO((struct IORequest *)treq);
			timer_pending = FALSE;
			if (answers != 1 || asked_again)
				break;
			asked_again = TRUE;
			send_request();
			start_timer(TXT_WAIT_S * 1000);
		}
		if (sig & SIGBREAKF_CTRL_C)
			break;
	}
	if (!have_stats)
	{
		printf("%s\n", conn_msg[0] ? conn_msg : "No statistics came from the Pi");
		return 5;
	}

	printf("Kernel:  %s\n", stats.kernel);
	printf("Cores:   %d\n", stats.ncores);
	for (i = 0; i < stats.ncores; i++)
		printf("Core %d:  %d%% busy\n", i, (int)stats.cpu[i]);
	if (stats.mem_total_kb)
		printf("Memory:  %ld / %ld MB used, %ld MB available\n",
			(long)((stats.mem_total_kb - stats.mem_avail_kb) / 1024),
			(long)(stats.mem_total_kb / 1024), (long)(stats.mem_avail_kb / 1024));
	if (stats.disk_total_mb)
		printf("Disk:    %ld / %ld MB used, %ld MB free\n",
			(long)(stats.disk_total_mb - stats.disk_free_mb),
			(long)stats.disk_total_mb, (long)stats.disk_free_mb);
	return 0;
}

static void handle_event(struct GuiEvent *ev)
{
	if (ev->type == GUI_EV_CLOSE || (ev->type == GUI_EV_MENU && ev->id == ID_QUIT))
		quit = TRUE;
	else if (ev->type == GUI_EV_GADGET && ev->id == ID_REFRESH &&
			ev->value >= 0 && ev->value < NREFRESH)
	{
		refresh_ms = refresh_values[ev->value];
		/* The new interval from now on */
		stop_timer();
		start_timer(connected ? refresh_ms : RETRY_MS);
	}
}

/* The timer: the next request, or the next try to connect */
static void handle_timer(void)
{
	static ULONG stalled = 0;

	if (!timer_pending || !CheckIO((struct IORequest *)treq))
		return;
	WaitIO((struct IORequest *)treq);
	timer_pending = FALSE;
	if (!gui)
	{
		/* No statistics in time: the window opens without them */
		if (!open_window(have_stats ? stats.ncores : DEF_CORES))
		{
			quit = TRUE;
			return;
		}
	}
	if (connected)
	{
		if (awaiting)
		{
			stalled += refresh_ms;
			if (stalled >= STALL_MS)
			{
				disconnect();
				strcpy(conn_msg, "The Pi doesn't answer - trying again");
			}
		}
		else
		{
			stalled = 0;
			send_request();
		}
	}
	else if (!pending_connect && a314_open)
	{
		stalled = 0;
		start_connect();
	}
	start_timer(connected ? refresh_ms : RETRY_MS);
}

int main(int argc, char **argv)
{
	ULONG portsig, tsig;
	int rc = 0;

	IntuitionBase = (struct IntuitionBase *)OpenLibrary((STRPTR)"intuition.library", 0);
	GfxBase = (struct GfxBase *)OpenLibrary((STRPTR)"graphics.library", 0);
	if (!IntuitionBase || !GfxBase)
	{
		rc = 20;
		goto cleanup;
	}
	read_args(argc, argv);

	mp = CreatePort(NULL, 0);
	tport = CreatePort(NULL, 0);
	if (mp)
	{
		cmsg = (struct A314_IORequest *)CreateExtIO(mp, sizeof(struct A314_IORequest));
		rmsg = (struct A314_IORequest *)CreateExtIO(mp, sizeof(struct A314_IORequest));
		wmsg = (struct A314_IORequest *)CreateExtIO(mp, sizeof(struct A314_IORequest));
		xmsg = (struct A314_IORequest *)CreateExtIO(mp, sizeof(struct A314_IORequest));
	}
	if (tport)
		treq = (struct timerequest *)CreateExtIO(tport, sizeof(struct timerequest));
	if (!cmsg || !rmsg || !wmsg || !xmsg || !treq)
	{
		report("Not enough memory");
		rc = 20;
		goto cleanup;
	}
	if (OpenDevice((STRPTR)TIMERNAME, UNIT_VBLANK, (struct IORequest *)treq, 0) != 0)
	{
		report("Cannot open timer.device");
		rc = 20;
		goto cleanup;
	}
	timer_open = TRUE;

	if (OpenDevice((STRPTR)A314_NAME, 0, (struct IORequest *)cmsg, 0) == 0)
	{
		a314_open = TRUE;
		memcpy(rmsg, cmsg, sizeof(struct A314_IORequest));
		memcpy(wmsg, cmsg, sizeof(struct A314_IORequest));
		memcpy(xmsg, cmsg, sizeof(struct A314_IORequest));
	}
	else
		strcpy(conn_msg, "a314.device is not installed");

	if (txt_mode)
	{
		if (!a314_open)
		{
			printf("%s\n", conn_msg);
			rc = 10;
		}
		else
			rc = txt_main();
		goto cleanup;
	}

	/* The window opens when the Pi has said how many cores it has, or after
	   FIRST_WAIT_MS without an answer */
	if (a314_open)
	{
		start_connect();
		start_timer(FIRST_WAIT_MS);
	}
	else if (!open_window(DEF_CORES))
	{
		report("Unable to open the window");
		rc = 20;
		goto cleanup;
	}

	portsig = 1L << mp->mp_SigBit;
	tsig = 1L << tport->mp_SigBit;
	while (!quit)
	{
		ULONG sig, winsig = gui ? gui_signal(gui) : 0;
		struct GuiEvent ev;

		show_msg();
		sig = Wait(portsig | tsig | winsig | SIGBREAKF_CTRL_C);
		if (sig & portsig && handle_a314_port())
		{
			if (!gui || stats.ncores != shown_cores)
			{
				if (!open_window(stats.ncores))
				{
					report("Unable to open the window");
					rc = 20;
					break;
				}
				if (!timer_pending)
					start_timer(refresh_ms);
			}
			show_stats();
		}
		if (sig & tsig)
			handle_timer();
		if (gui && (sig & winsig))
			while (!quit && gui_event(gui, &ev))
				handle_event(&ev);
		if (sig & SIGBREAKF_CTRL_C)
			quit = TRUE;
	}

cleanup:
	if (a314_open)
	{
		disconnect();
		CloseDevice((struct IORequest *)cmsg);
	}
	if (timer_open)
	{
		stop_timer();
		CloseDevice((struct IORequest *)treq);
	}
	gui_close(gui);
	gui = NULL;
	if (treq)
		DeleteExtIO((struct IORequest *)treq);
	if (tport)
		DeletePort(tport);
	if (xmsg)
		DeleteExtIO((struct IORequest *)xmsg);
	if (wmsg)
		DeleteExtIO((struct IORequest *)wmsg);
	if (rmsg)
		DeleteExtIO((struct IORequest *)rmsg);
	if (cmsg)
		DeleteExtIO((struct IORequest *)cmsg);
	if (mp)
		DeletePort(mp);
	if (GfxBase)
		CloseLibrary((struct Library *)GfxBase);
	if (IntuitionBase)
		CloseLibrary((struct Library *)IntuitionBase);
	return rc;
}

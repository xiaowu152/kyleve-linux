/*
 * lxterm — framebuffer terminal + on-screen keyboard
 * for GT-S7562C (kyleve / BCM21664), kernel has no CONFIG_VT,
 * so we drive /dev/graphics/fb0 directly and read touch from evdev.
 *
 * build: arm-linux-gnueabihf-gcc -O2 -static -o lxterm lxterm.c font8x16.c -lutil
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <pty.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <linux/fb.h>
#include <linux/input.h>

extern const unsigned char fontdata_8x16[4096];

/* ---------------- framebuffer ---------------- */
static unsigned char *fbp;
static int SW, SH, BPP, LINE;
static int fb_fd = -1;

#define C_BG      0x0d1014
#define C_FG      0xd8d8d8
#define C_HDRBG   0x14181d
#define C_HDRFG   0x7fb3e0
#define C_KEYBG   0x20262c
#define C_KEYFG   0xe6e6e6
#define C_KEYDN   0x3b6ea5
#define C_CURSOR  0x6fb3a8

static inline void px(int x, int y, unsigned long c)
{
	if ((unsigned)x >= (unsigned)SW || (unsigned)y >= (unsigned)SH)
		return;
	unsigned char *p = fbp + (long)y * LINE + (long)x * (BPP >> 3);
	if (BPP == 16) {
		unsigned r = (c >> 16) & 0xff, g = (c >> 8) & 0xff, b = c & 0xff;
		*(unsigned short *)p = (unsigned short)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
	} else if (BPP == 32) {
		*(unsigned int *)p = (unsigned int)c;
	}
}

static void fill(int x, int y, int w, int h, unsigned long c)
{
	int i, j;
	for (j = 0; j < h; j++)
		for (i = 0; i < w; i++)
			px(x + i, y + j, c);
}

static void draw_char(int x, int y, unsigned char ch, unsigned long c, int scale)
{
	const unsigned char *g;
	int row, col;
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	g = fontdata_8x16 + (int)ch * 16;
	for (row = 0; row < 16; row++) {
		unsigned char bits = g[row];
		for (col = 0; col < 8; col++) {
			if (bits & (0x80 >> col))
				fill(x + col * scale, y + row * scale, scale, scale, c);
		}
	}
}

static int fb_open_dev(void)
{
	const char *paths[] = { "/dev/fb0", "/dev/graphics/fb0", "/dev/fb", NULL };
	struct fb_var_screeninfo vi;
	struct fb_fix_screeninfo fi;
	int i;
	for (i = 0; paths[i]; i++) {
		fb_fd = open(paths[i], O_RDWR);
		if (fb_fd < 0)
			fb_fd = open(paths[i], O_WRONLY);
		if (fb_fd < 0)
			continue;
		if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vi) < 0 ||
		    ioctl(fb_fd, FBIOGET_FSCREENINFO, &fi) < 0) {
			close(fb_fd);
			fb_fd = -1;
			continue;
		}
		SW = vi.xres;
		SH = vi.yres;
		BPP = vi.bits_per_pixel;
		LINE = fi.line_length;
		fbp = mmap(NULL, LINE * vi.yres_virtual, PROT_READ | PROT_WRITE,
			   MAP_SHARED, fb_fd, 0);
		if (fbp == MAP_FAILED) {
			fbp = NULL;
			close(fb_fd);
			fb_fd = -1;
			continue;
		}
		fprintf(stderr, "fb: %s %dx%d %dbpp line=%d\n", paths[i], SW, SH, BPP, LINE);
		return 0;
	}
	return -1;
}

/* ---------------- terminal model ---------------- */
#define COLS 30
#define ROWS 14
static unsigned char scr[ROWS][COLS];
static int cur_x, cur_y;
static int esc_state;
static char esc_buf[96];
static int esc_len;
static int have_new_output;
static int cursor_on = 1;

static void term_scroll(void)
{
	memmove(scr[0], scr[1], sizeof(unsigned char) * (ROWS - 1) * COLS);
	memset(scr[ROWS - 1], ' ', COLS);
}

static void term_putc(unsigned char c)
{
	switch (esc_state) {
	case 1: /* got ESC */
		if (c == '[') { esc_state = 2; esc_len = 0; }
		else if (c == '(' || c == ')' || c == '#' || c == '=') esc_state = 4;
		else esc_state = 0;
		return;
	case 2: /* CSI */
		if ((c >= '0' && c <= '9') || c == ';' || c == '?') {
			if (esc_len < (int)sizeof(esc_buf) - 1) esc_buf[esc_len++] = c;
			return;
		}
		/* final byte: handle a few useful ones, ignore the rest */
		if (c == 'J') { /* clear screen */
			int i, j; int n = 0;
			if (esc_len) n = atoi(esc_buf);
			if (n == 2 || n == 3) {
				for (i = 0; i < ROWS; i++) for (j = 0; j < COLS; j++) scr[i][j] = ' ';
				cur_x = cur_y = 0;
			}
		} else if (c == 'K') {
			int j;
			for (j = cur_x; j < COLS; j++) scr[cur_y][j] = ' ';
		} else if (c == 'H' || c == 'f') {
			int r = 1, cc = 1;
			if (esc_len) {
				char *semi = strchr(esc_buf, ';');
				if (semi) { *semi = 0; r = atoi(esc_buf); cc = atoi(semi + 1); }
				else r = atoi(esc_buf);
			}
			cur_y = (r > 0 ? r - 1 : 0);
			cur_x = (cc > 0 ? cc - 1 : 0);
			if (cur_y >= ROWS) cur_y = ROWS - 1;
			if (cur_x >= COLS) cur_x = COLS - 1;
		} else if (c == 'A') { if (cur_y > 0) cur_y--; }
		else if (c == 'B') { if (cur_y < ROWS - 1) cur_y++; }
		else if (c == 'C') { if (cur_x < COLS - 1) cur_x++; }
		else if (c == 'D') { if (cur_x > 0) cur_x--; }
		/* m (colors), h/l (modes), r, etc: ignore */
		esc_state = 0;
		return;
	case 4: /* ESC ( X */
		esc_state = 0;
		return;
	}

	if (c == 0x1b) { esc_state = 1; return; }
	if (c == '\r') { cur_x = 0; return; }
	if (c == '\n') { cur_x = 0; cur_y++; if (cur_y >= ROWS) { cur_y = ROWS - 1; term_scroll(); } have_new_output = 1; return; }
	if (c == '\b') { if (cur_x > 0) cur_x--; scr[cur_y][cur_x] = ' '; return; }
	if (c == '\t') { cur_x = (cur_x + 4) & ~3; if (cur_x >= COLS) cur_x = COLS - 1; return; }
	if (c == 0x07 || c == 0x0f || c == 0x0e) return;
	if (c < 0x20) return;
	if (cur_x >= COLS) { cur_x = 0; cur_y++; if (cur_y >= ROWS) { cur_y = ROWS - 1; term_scroll(); } }
	scr[cur_y][cur_x] = (c > 0x7e) ? '?' : c;
	cur_x++;
	have_new_output = 1;
}

/* ---------------- layout ---------------- */
static int HDR_H, KBH, KH, KW, TERM_Y, TERM_H;

/* ---------------- on-screen keyboard ---------------- */
typedef struct { const char *label; const char *seq; int cells; } Key;

static const Key kbA[5][10] = {
	{ {"1","1",1},{"2","2",1},{"3","3",1},{"4","4",1},{"5","5",1},
	  {"6","6",1},{"7","7",1},{"8","8",1},{"9","9",1},{"0","0",1} },
	{ {"q","q",1},{"w","w",1},{"e","e",1},{"r","r",1},{"t","t",1},
	  {"y","y",1},{"u","u",1},{"i","i",1},{"o","o",1},{"p","p",1} },
	{ {"a","a",1},{"s","s",1},{"d","d",1},{"f","f",1},{"g","g",1},
	  {"h","h",1},{"j","j",1},{"k","k",1},{"l","l",1},{"\x7f","\x7f",1} },
	{ {"z","z",1},{"x","x",1},{"c","c",1},{"v","v",1},{"b","b",1},
	  {"n","n",1},{"m","m",1},{",",",",1},{".",".",1},{"#",NULL,1} },
	{ {"^C","\x03",1},{"RET","\r",2},{"      "," ",2},{"<","\x1b[D",1},{" >","\x1b[C",1},{"^","\x1b[A",1},{"v","\x1b[B",1},{"TAB","\t",1} },
};

static const Key kbS[5][10] = {
	{ {"|","|",1},{"&","&",1},{";",";",1},{"$","$",1},{"`","`",1},
	  {"\"","\"",1},{"'","'",1},{"(","(",1},{")",")",1},{"\\","\\",1} },
	{ {"@","@",1},{"#","#",1},{"%","%",1},{"^","^",1},{"*","*",1},
	  {"+","+",1},{"=","=",1},{"[","[",1},{"]","]",1},{":",":",1} },
	{ {"a","a",1},{"s","s",1},{"d","d",1},{"f","f",1},{"g","g",1},
	  {"h","h",1},{"j","j",1},{"k","k",1},{"l","l",1},{"\x7f","\x7f",1} },
	{ {"z","z",1},{"x","x",1},{"c","c",1},{"v","v",1},{"b","b",1},
	  {"n","n",1},{"m","m",1},{"<",",",1},{">",".",1},{"A",NULL,1} },
	{ {"^C","\x03",1},{"RET","\r",2},{"      "," ",2},{"<","\x1b[D",1},{" >","\x1b[C",1},{"^","\x1b[A",1},{"v","\x1b[B",1},{"TAB","\t",1} },
};

static int sym_mode;
static int key_dn_row = -1, key_dn_col = -1, key_dn_idx = -1;

static const Key *cur_kb(int r, int idx)
{
	return sym_mode ? &kbS[r][idx] : &kbA[r][idx];
}

static int key_rect(int r, int idx, int *kx, int *kw)
{
	int i, cx = 0;
	for (i = 0; i < idx; i++) {
		const Key *k = cur_kb(r, i);
		cx += k->cells ? k->cells : 1;
	}
	*kx = cx * KW;
	*kw = (cur_kb(r, idx)->cells ? cur_kb(r, idx)->cells : 1) * KW;
	return 0;
}

/* ---------------- rendering ---------------- */
static void draw_kb(void)
{
	int r, i, x, w, y, dn;
	for (r = 0; r < 5; r++) {
		y = SH - KBH + r * KH;
		for (i = 0; i < 10; i++) {
			const Key *k = cur_kb(r, i);
			int cells = k->cells ? k->cells : 1;
			key_rect(r, i, &x, &w);
			if (!k->label) continue;
			dn = (r == key_dn_row && i == key_dn_col);
			fill(x + 1, y + 1, w - 2, KH - 2, dn ? C_KEYDN : C_KEYBG);
			/* label centered, scale 2 for short labels */
			if (k->seq == NULL && cells == 1 && k->label[0] == '#') {
				draw_char(x + w / 2 - 8, y + KH / 2 - 16, '1', C_KEYFG, 2);
				draw_char(x + w / 2 - 8 + 16, y + KH / 2 - 16, '2', C_KEYFG, 2);
				draw_char(x + w / 2 - 8 + 32, y + KH / 2 - 16, '3', C_KEYFG, 2);
			} else if (k->seq == NULL && cells == 1 && k->label[0] == 'A') {
				draw_char(x + w / 2 - 8, y + KH / 2 - 16, 'A', C_KEYFG, 2);
				draw_char(x + w / 2 - 8 + 16, y + KH / 2 - 16, 'B', C_KEYFG, 2);
				draw_char(x + w / 2 - 8 + 32, y + KH / 2 - 16, 'C', C_KEYFG, 2);
			} else {
				int n = (int)strlen(k->label);
				int sc = (n <= 2) ? 2 : 1;
				int tw = n * 8 * sc;
				int tx = x + (w - tw) / 2;
				int ty = y + (KH - 16 * sc) / 2;
				int j;
				for (j = 0; j < n; j++)
					draw_char(tx + j * 8 * sc, ty, (unsigned char)k->label[j], C_KEYFG, sc);
			}
		}
	}
}

static void render(void)
{
	int i, j;
	/* header */
	fill(0, 0, SW, HDR_H, C_HDRBG);
	{
		const char *t = sym_mode ? "kyleve-linux  [123]" : "kyleve-linux  [abc]";
		int n = (int)strlen(t);
		for (i = 0; i < n; i++)
			draw_char(4 + i * 8, 0, (unsigned char)t[i], C_HDRFG, 1);
	}
	/* terminal area */
	fill(0, TERM_Y, SW, TERM_H, C_BG);
	for (j = 0; j < ROWS; j++)
		for (i = 0; i < COLS; i++)
			if (scr[j][i] != ' ')
				draw_char(i * 16, TERM_Y + j * 32, scr[j][i], C_FG, 2);
	if (cursor_on && cur_y < ROWS && cur_x < COLS)
		fill(cur_x * 16, TERM_Y + cur_y * 32 + 26, 14, 4, C_CURSOR);
	draw_kb();
}

/* ---------------- touch input ---------------- */
static int in_fd = -1;
static int absx_min, absx_max = 1, absy_min, absy_max = 1;
static int raw_x, raw_y, touching;
static int last_sx, last_sy;

static int input_try(int fd)
{
	unsigned long absbits[8] = {0};
	struct input_absinfo ai;
	if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0)
		return -1;
#define BIT(x) (absbits[(x) / (8 * sizeof(long))] & (1UL << ((x) % (8 * sizeof(long)))))
	if (BIT(ABS_MT_POSITION_X) || BIT(ABS_X)) {
		ioctl(fd, EVIOCGABS(ABS_X), &ai);
		absx_min = ai.minimum ? ai.minimum : 0;
		absx_max = ai.maximum ? ai.maximum : 1;
		ioctl(fd, EVIOCGABS(ABS_Y), &ai);
		absy_min = ai.minimum ? ai.minimum : 0;
		absy_max = ai.maximum ? ai.maximum : 1;
		return 0;
	}
	return -1;
#undef BIT
}

static int input_open(void)
{
	char path[64];
	int i, fd;
	for (i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fd < 0)
			continue;
		if (input_try(fd) == 0) {
			fprintf(stderr, "touch: %s range %d-%d / %d-%d\n",
				path, absx_min, absx_max, absy_min, absy_max);
			return fd;
		}
		close(fd);
	}
	return -1;
}

static int lx_master_fd = -1;

static void send_seq(const char *s)
{
	int m = lx_master_fd;
	if (m < 0 || !s) return;
	write(m, (const void *)s, strlen(s));
}

static void handle_key_down(int sx, int sy)
{
	int r, i, x, w, y;
	for (r = 0; r < 5; r++) {
		y = SH - KBH + r * KH;
		if (sy < y || sy >= y + KH) continue;
		for (i = 0; i < 10; i++) {
			const Key *k = cur_kb(r, i);
			if (!k->label) continue;
			key_rect(r, i, &x, &w);
			if (sx >= x && sx < x + w) {
				key_dn_row = r; key_dn_col = i; key_dn_idx = i;
				return;
			}
		}
	}
	key_dn_row = -1;
}

static void handle_key_up(int sx, int sy)
{
	if (key_dn_row < 0) return;
	/* same key still under finger? */
	if (sy >= SH - KBH + key_dn_row * KH && sy < SH - KBH + (key_dn_row + 1) * KH) {
		int x, w;
		key_rect(key_dn_row, key_dn_col, &x, &w);
		if (sx >= x && sx < x + w) {
			const Key *k = cur_kb(key_dn_row, key_dn_col);
			if (k->seq == NULL) {
				sym_mode = !sym_mode;   /* # / A 切换键 */
			} else {
				send_seq(k->seq);
			}
		}
	}
	key_dn_row = -1;
}

static void handle_input_events(void)
{
	struct input_event ev[32];
	int n, i;
	for (;;) {
		n = read(in_fd, ev, sizeof(ev));
		if (n <= 0) break;
		n /= (int)sizeof(struct input_event);
		for (i = 0; i < n; i++) {
			if (ev[i].type == EV_ABS) {
				if (ev[i].code == ABS_X || ev[i].code == ABS_MT_POSITION_X) raw_x = ev[i].value;
				else if (ev[i].code == ABS_Y || ev[i].code == ABS_MT_POSITION_Y) raw_y = ev[i].value;
				else if (ev[i].code == ABS_MT_TRACKING_ID) {
					int sx = (raw_x - absx_min) * SW / (absx_max - absx_min);
					int sy = (raw_y - absy_min) * SH / (absy_max - absy_min);
					last_sx = sx; last_sy = sy;
					if (ev[i].value >= 0) { touching = 1; handle_key_down(sx, sy); }
					else { touching = 0; handle_key_up(sx, sy); }
					render();
				}
			} else if (ev[i].type == EV_KEY) {
				if (ev[i].code == BTN_TOUCH || ev[i].code == BTN_MOUSE) {
					if (ev[i].value) {
						touching = 1;
						last_sx = (raw_x - absx_min) * SW / (absx_max - absx_min);
						last_sy = (raw_y - absy_min) * SH / (absy_max - absy_min);
						handle_key_down(last_sx, last_sy);
						render();
					} else {
						touching = 0;
						last_sx = (raw_x - absx_min) * SW / (absx_max - absx_min);
						last_sy = (raw_y - absy_min) * SH / (absy_max - absy_min);
						handle_key_up(last_sx, last_sy);
						render();
					}
				}
			}
		}
	}
}

/* ---------------- main ---------------- */
static void splash(int msg_no_rootfs)
{
	int i;
	fill(0, 0, SW, SH, C_BG);
	if (msg_no_rootfs) {
		const char *l1 = "lxterm: /dev/fb0 ok";
		const char *l2 = "no shell (/bin/sh missing)";
		for (i = 0; l1[i]; i++) draw_char(20 + i * 16, 100, (unsigned char)l1[i], C_FG, 2);
		for (i = 0; l2[i]; i++) draw_char(20 + i * 16, 140, (unsigned char)l2[i], C_FG, 2);
	} else {
		const char *l1 = "kyleve-linux";
		const char *l2 = "starting shell ...";
		for (i = 0; l1[i]; i++) draw_char(20 + i * 16, 120, (unsigned char)l1[i], C_HDRFG, 2);
		for (i = 0; l2[i]; i++) draw_char(20 + i * 16, 160, (unsigned char)l2[i], C_FG, 2);
	}
}

int main(void)
{
	int mfd, sfd, pid, i, j;
	struct winsize ws;

	signal(SIGCHLD, SIG_IGN);

	if (fb_open_dev() < 0) {
		fprintf(stderr, "no framebuffer\n");
		return 1;
	}

	KH = SH / 12;                 /* keyboard row height */
	if (KH < 48) KH = 48;
	if (KH > 90) KH = 90;
	KBH = KH * 5;
	HDR_H = 20;
	KW = SW / 10;
	TERM_Y = HDR_H;
	TERM_H = SH - KBH - HDR_H;

	for (i = 0; i < ROWS; i++) for (j = 0; j < COLS; j++) scr[i][j] = ' ';

	splash(0);
	sleep(1);

	/* pty */
	ws.ws_row = ROWS;
	ws.ws_col = COLS;
	ws.ws_xpixel = SW;
	ws.ws_ypixel = SH;
	if (openpty(&mfd, &sfd, NULL, NULL, &ws) < 0) {
		splash(1);
		sleep(5);
		return 1;
	}
	lx_master_fd = mfd;

	pid = fork();
	if (pid == 0) {
		setsid();
		ioctl(sfd, TIOCSCTTY, 0);
		dup2(sfd, 0); dup2(sfd, 1); dup2(sfd, 2);
		close(mfd); close(sfd); close(fb_fd);
		setenv("TERM", "linux", 1);
		setenv("HOME", "/root", 1);
		setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
		setenv("PS1", "\\w # ", 1);
		chdir("/");
		execl("/bin/sh", "sh", "-i", (char *)NULL);
		_exit(127);
	}
	close(sfd);

	term_putc('\n');
	{
		const char *b = "lxterm ready. tap keys below.";
		for (i = 0; b[i]; i++) term_putc((unsigned char)b[i]);
		term_putc('\n');
	}

	in_fd = input_open();
	render();

	for (;;) {
		struct pollfd p[2];
		int np = 1;
		p[0].fd = mfd; p[0].events = POLLIN; p[0].revents = 0;
		if (in_fd >= 0) { p[1].fd = in_fd; p[1].events = POLLIN; p[1].revents = 0; np = 2; }
		if (poll(p, np, 1000) < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (p[0].revents & POLLIN) {
			char buf[512];
			int n = read(mfd, buf, sizeof(buf));
			if (n > 0) {
				int k;
				for (k = 0; k < n; k++) term_putc((unsigned char)buf[k]);
			} else if (n == 0) {
				for (i = 0; i < (int)sizeof(" [shell exited]") - 1; i++)
					term_putc((unsigned char)" [shell exited]"[i]);
				term_putc('\n');
			}
		}
		if (np == 2 && (p[1].revents & POLLIN))
			handle_input_events();

		cursor_on = !cursor_on;
		render();
	}
	return 0;
}

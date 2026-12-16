/* lok - a pretty screen locker for X
 *
 * Based on slock by the suckless.org community.
 * See LICENSE file for license details. */

#include <ctype.h>
#include <errno.h>
#include <grp.h>
#include <locale.h>
#include <poll.h>
#include <pwd.h>
#include <shadow.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <crypt.h>
#include <sys/mman.h>
#include <sys/types.h>
#ifdef __linux__
#include <sys/timerfd.h>
#endif

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/dpms.h>

#include <cairo/cairo.h>
#include <cairo/cairo-xlib.h>
#include <pango/pangocairo.h>

#include "arg.h"
#include "fingerprint.h"
#include "settings.h"

char *argv0;

struct lock {
	int screen;
	Window root, win;
	Pixmap pmap;		/* invisible cursor bitmap */
	Pixmap buf;		/* off-screen pixmap for double buffering */
	GC gc;			/* gc for XCopyArea (graphics_exposures=0) */
	int w, h;
	cairo_surface_t *bufsurf;
	XRRMonitorInfo *monitors;
	int nmonitors, monitors_dirty, dirty;
};

struct xrandr {
	int active;
	int evbase;
	int errbase;
	int monitor_support;
	int event_mask;
};

static struct settings settings;
static struct xrandr rr;
static double ui_scale;
static int failcount = 0;
static int caps = 0;
static struct fingerprint fingerprint = { .fd = -1, .pid = -1 };

static void
stopfingerprint(void)
{
	fingerprint_stop(&fingerprint);
}

static void die(const char *errstr, ...) __attribute__((noreturn));

static void
die(const char *errstr, ...)
{
	va_list ap;

	va_start(ap, errstr);
	vfprintf(stderr, errstr, ap);
	va_end(ap);
	exit(1);
}

#ifdef __linux__
#include <fcntl.h>
#include <linux/oom.h>

static void
dontkillme(void)
{
	FILE *f;
	const char oomfile[] = "/proc/self/oom_score_adj";

	if (!(f = fopen(oomfile, "w"))) {
		if (errno == ENOENT)
			return;
		fprintf(stderr, "lok: fopen %s: %s\n", oomfile,
		        strerror(errno));
		return;
	}
	fprintf(f, "%d", OOM_SCORE_ADJ_MIN);
	if (fclose(f)) {
		if (errno == EACCES)
			fprintf(stderr, "lok: unable to disable OOM killer "
			        "(run suid/sgid for full protection)\n");
		else
			fprintf(stderr, "lok: fclose %s: %s\n",
			        oomfile, strerror(errno));
	}
}
#endif

static const char *
gethash(void)
{
	const char *hash;
	struct passwd *pw;
	struct spwd *sp;

	/* Check if the current user has a password entry */
	errno = 0;
	if (!(pw = getpwuid(getuid()))) {
		if (errno)
			die("lok: getpwuid: %s\n", strerror(errno));
		else
			die("lok: cannot retrieve password entry\n");
	}
	hash = pw->pw_passwd;

	if (!strcmp(hash, "x")) {
		if (!(sp = getspnam(pw->pw_name)))
			die("lok: getspnam: cannot retrieve shadow entry. "
			    "Make sure to suid or sgid lok.\n");
		hash = sp->sp_pwdp;
	} else if (!strcmp(hash, "*")) {
		die("lok: getpwuid: cannot retrieve password entry. "
		    "Make sure to suid or sgid lok.\n");
	}

	return hash;
}

static int
getcaps(Display *dpy)
{
	XkbStateRec st;

	if (XkbGetState(dpy, XkbUseCoreKbd, &st) == Success)
		return (st.locked_mods & LockMask) != 0;
	return 0;
}

static double
sessionscale(Display *dpy)
{
	Atom type;
	int format;
	unsigned long count, remaining;
	unsigned char *data = NULL;
	char *line, *next, *value, *end;
	double dpi = 96.0;

	/* Read the live resource property, which Xlib otherwise caches at startup. */
	if (XGetWindowProperty(dpy, RootWindow(dpy, 0), XA_RESOURCE_MANAGER, 0,
	                       256 * 1024, False, XA_STRING, &type, &format,
	                       &count, &remaining, &data) == Success &&
	    type == XA_STRING && format == 8 && count && !remaining) {
		for (line = strtok_r((char *)data, "\n", &next); line;
		     line = strtok_r(NULL, "\n", &next)) {
			value = strchr(line, ':');
			if (!value)
				continue;
			*value++ = '\0';
			if (strcmp(g_strstrip(line), "Xft.dpi") != 0)
				continue;
			dpi = g_ascii_strtod(g_strstrip(value), &end);
			if (*end)
				dpi = 96.0;
		}
	}
	XFree(data);
	/* Keep accidental extreme values from making the prompt unusable. */
	return dpi >= 24 && dpi <= 1536 ? dpi / 96.0 : 1.0;
}

static PangoLayout *
mklayout(cairo_t *cr, const char *font, const char *text)
{
	PangoLayout *layout;
	PangoFontDescription *desc;

	layout = pango_cairo_create_layout(cr);
	desc = pango_font_description_from_string(font);
	pango_layout_set_font_description(layout, desc);
	pango_font_description_free(desc);
	pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
	pango_layout_set_text(layout, text, -1);
	return layout;
}

/* expand a strftime(3) format string into buf; buf is empty on failure */
static void
fmtdatetime(char *buf, size_t n, const char *fmt)
{
	time_t t;

	buf[0] = '\0';
	if (!fmt || !fmt[0])
		return;
	t = time(NULL);
	if (!strftime(buf, n, fmt, localtime(&t)))
		buf[0] = '\0';
}

/* Vector fingerprint: transparent between rounded concentric ridges. */
static void
drawfingerprint(cairo_t *cr, double x, double y)
{
	int i;
	double alpha = fingerprint.state == FP_READING ? 1.0 : 0.28;
	cairo_save(cr);
	cairo_translate(cr, x, y);
	cairo_new_path(cr);
	cairo_set_line_width(cr, 2.2);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_source_rgba(cr, settings.foreground[0], settings.foreground[1],
	                      settings.foreground[2], alpha);
	for (i = 0; i < 4; i++) {
		double r = 6 + i * 4;
		cairo_move_to(cr, -r + 1, 20 - i);
		cairo_curve_to(cr, -r + 3, 15, -r, 9, -r, -2);
		cairo_arc(cr, 0, -2, r, 3.141592654, 6.283185307);
		cairo_curve_to(cr, r, 10, r - 4, 17, r - 6, 21 - i);
		cairo_stroke(cr);
	}
	cairo_move_to(cr, 0, -2);
	cairo_curve_to(cr, -2, 5, 3, 12, 0, 21);
	cairo_stroke(cr);
	if (fingerprint.state == FP_FAILED || fingerprint.fd < 0) {
		cairo_set_source_rgb(cr, 0.95, 0.28, 0.30);
		cairo_arc(cr, 21, 21, 9, 0, 6.283185307);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_move_to(cr, 18, 18);
		cairo_line_to(cr, 24, 24);
		cairo_move_to(cr, 24, 18);
		cairo_line_to(cr, 18, 24);
		cairo_stroke(cr);
	}
	cairo_restore(cr);
}

static void
drawglow(cairo_t *cr, double width, double height)
{
	double x = width / 2, y = height / 2;
	double radius = 0.43 * (width < height ? width : height);
	const double *color = settings.background_glow_color;
	cairo_pattern_t *glow;

	if (radius > 520)
		radius = 520;
	glow = cairo_pattern_create_radial(x, y, 0, x, y, radius);
	cairo_pattern_add_color_stop_rgba(glow, 0, color[0], color[1], color[2], 0.34);
	cairo_pattern_add_color_stop_rgba(glow, 0.45, color[0], color[1], color[2], 0.15);
	cairo_pattern_add_color_stop_rgba(glow, 1, color[0], color[1], color[2], 0);
	cairo_set_source(cr, glow);
	cairo_rectangle(cr, x - radius, y - radius, 2 * radius, 2 * radius);
	cairo_fill(cr);
	cairo_pattern_destroy(glow);
}

/* Draw the centered content and the footer for one monitor. */
static void
drawmon(cairo_t *cr, int mx, int my, int mw, int mh, int state)
{
	PangoLayout *lay[3], *flay;
	const double *col[3];
	const char *sub, *title, *footer;
	char titlebuf[256], subbuf[256], footbuf[256];
	char *attempts = NULL;
	int w[3], h[3], fw, fh, n = 0, i, total = 0;
	double width = mw / ui_scale, height = mh / ui_scale, y;

	cairo_save(cr);
	cairo_translate(cr, mx, my);
	cairo_scale(cr, ui_scale, ui_scale);
	if (settings.background_glow)
		drawglow(cr, width, height);

	/* title — expand strftime codes when enabled */
	title = settings.title;
	if (settings.title && settings.title[0] && settings.title_datetime &&
	    strchr(settings.title, '%')) {
		fmtdatetime(titlebuf, sizeof(titlebuf), settings.title);
		if (titlebuf[0])
			title = titlebuf;
	}

	/* subtitle — expand strftime codes when enabled */
	sub = settings.subtitle;
	if (state == FAILED && failcount > 0) {
		attempts = settings_format_attempts(failcount == 1 ? settings.failed_attempt :
		                                    settings.failed_attempts, failcount);
		sub = attempts;
	} else if (state == CAPS) {
		sub = settings.caps_lock;
	} else if (sub && sub[0] && settings.subtitle_datetime &&
	           strchr(sub, '%')) {
		fmtdatetime(subbuf, sizeof(subbuf), sub);
		if (subbuf[0])
			sub = subbuf;
	}

	if (settings.show_emoji && settings.emoji[state] && settings.emoji[state][0]) {
		lay[n] = mklayout(cr, settings.emoji_font, settings.emoji[state]);
		col[n++] = settings.foreground;
	}
	if (title && title[0]) {
		lay[n] = mklayout(cr, settings.title_font, title);
		col[n++] = settings.foreground;
	}
	if (sub && sub[0]) {
		lay[n] = mklayout(cr, settings.subtitle_font, sub);
		col[n++] = settings.dim_foreground;
	}
	g_free(attempts);

	for (i = 0; i < n; i++) {
		pango_layout_get_pixel_size(lay[i], &w[i], &h[i]);
		total += h[i] + (i > 0 ? settings.text_gap : 0);
	}
	y = (height - total) / 2;
	for (i = 0; i < n; i++) {
		cairo_set_source_rgb(cr, col[i][0], col[i][1], col[i][2]);
		cairo_move_to(cr, (width - w[i]) / 2, y);
		pango_cairo_show_layout(cr, lay[i]);
		y += h[i] + settings.text_gap;
		g_object_unref(lay[i]);
	}

	if (settings.fingerprint_enabled && settings.show_fingerprint_icon)
		drawfingerprint(cr, width / 2, y + 42);

	/* footer — expand strftime codes when enabled */
	footer = settings.footer;
	if (settings.footer && settings.footer[0] && settings.footer_datetime &&
	    strchr(settings.footer, '%')) {
		fmtdatetime(footbuf, sizeof(footbuf), settings.footer);
		if (footbuf[0])
			footer = footbuf;
	}
	if (footer && footer[0]) {
		flay = mklayout(cr, settings.footer_font, footer);
		pango_layout_get_pixel_size(flay, &fw, &fh);
		cairo_set_source_rgb(cr, settings.dim_foreground[0], settings.dim_foreground[1],
		                     settings.dim_foreground[2]);
		cairo_move_to(cr, (width - fw) / 2, height - fh - settings.bottom_margin);
		pango_cairo_show_layout(cr, flay);
		g_object_unref(flay);
	}
	cairo_restore(cr);
}

static void
refreshmonitors(Display *dpy, struct lock *lock)
{
	if (!rr.monitor_support)
		return;
	if (lock->monitors)
		XRRFreeMonitors(lock->monitors);
	lock->nmonitors = 0;
	lock->monitors = XRRGetMonitors(dpy, lock->root, True, &lock->nmonitors);
	if (!lock->monitors)
		return;

	/* Cloned outputs share the same pixels even when their modes differ.
	 * Center one prompt in the area that all screens in the clone can see. */
	int count = 0;
	for (int i = 0; i < lock->nmonitors; i++) {
		XRRMonitorInfo *mon = &lock->monitors[i];
		int j = 0;
		while (j < count && (lock->monitors[j].x != mon->x || lock->monitors[j].y != mon->y))
			j++;
		if (j == count) {
			lock->monitors[count++] = *mon;
			continue;
		}
		XRRMonitorInfo *clone = &lock->monitors[j];
		if (mon->width < clone->width)
			clone->width = mon->width;
		if (mon->height < clone->height)
			clone->height = mon->height;
	}
	lock->nmonitors = count;
}

static void
drawlock(Display *dpy, struct lock *lock, int state)
{
	cairo_t *cr;
	int i, bgstate = state;

	if (!settings.typing_background_feedback &&
	    (state == INPUT || state == INPUT_ALT))
		bgstate = INIT;

	cr = cairo_create(lock->bufsurf);

	/* render into off-screen pixmap */
	cairo_set_source_rgb(cr, settings.background[bgstate][0],
	                     settings.background[bgstate][1],
	                     settings.background[bgstate][2]);
	cairo_paint(cr);

	/* Draw once per distinct monitor area. */
	if (lock->monitors && lock->nmonitors > 0) {
		for (i = 0; i < lock->nmonitors; i++) {
			XRRMonitorInfo *mon = &lock->monitors[i];
			drawmon(cr, mon->x, mon->y, mon->width, mon->height, state);
		}
	} else {
		drawmon(cr, 0, 0, lock->w, lock->h, state);
	}

	cairo_destroy(cr);
	cairo_surface_flush(lock->bufsurf);

	/* copy complete frame to window atomically */
	XCopyArea(dpy, lock->buf, lock->win, lock->gc,
	          0, 0, lock->w, lock->h, 0, 0);
	XFlush(dpy);
}

static void
resizelock(Display *dpy, struct lock *lock, int w, int h)
{
	if (w == lock->w && h == lock->h)
		return;
	lock->w = w;
	lock->h = h;
	XResizeWindow(dpy, lock->win, w, h);
	cairo_surface_destroy(lock->bufsurf);
	XFreePixmap(dpy, lock->buf);
	lock->buf = XCreatePixmap(dpy, lock->win, w, h, DefaultDepth(dpy, lock->screen));
	lock->bufsurf = cairo_xlib_surface_create(dpy, lock->buf,
	                DefaultVisual(dpy, lock->screen), w, h);
}

static int
clocktimer(void)
{
#ifdef __linux__
	const struct itimerspec tick = { .it_interval = { 1, 0 }, .it_value = { 1, 0 } };
	/* An elapsed tick is ready as soon as the kernel resumes the process. */
	int fd = timerfd_create(CLOCK_BOOTTIME, TFD_CLOEXEC | TFD_NONBLOCK);
	if (fd >= 0) {
		if (timerfd_settime(fd, 0, &tick, NULL) == 0)
			return fd;
		close(fd);
	}
#endif
	return -1;
}

static void
readpw(Display *dpy, struct lock **locks, int nscreens, const char *hash)
{
	enum { X_EVENTS, FP_EVENTS, CLOCK_EVENTS };
	struct pollfd fds[] = {
		[X_EVENTS] = { ConnectionNumber(dpy), POLLIN, 0 },
		[FP_EVENTS] = { -1, POLLIN, 0 },
		[CLOCK_EVENTS] = { -1, POLLIN, 0 },
	};
	XEvent ev;
	KeySym ksym;
	static char passwd[256];
	char buf[32];
	const char *inputhash;
	unsigned int len = 0;
	int num, s, alt = 0, failure = 0, running = 1;
	int oldc = caps ? CAPS : INIT, color;
	int need_timer, has_title_dt, has_sub_dt, has_footer_dt;
	int fingerprint_feedback = settings.fingerprint_enabled && settings.show_fingerprint_icon;
	char last_title[256] = "", last_sub[256] = "", last_footer[256] = "";

	/* check which text fields have live strftime codes enabled */
	has_title_dt  = settings.title_datetime  && settings.title  &&
	                settings.title[0]  && strchr(settings.title, '%');
	has_sub_dt    = settings.subtitle_datetime && settings.subtitle    &&
	                settings.subtitle[0]    && strchr(settings.subtitle, '%');
	has_footer_dt = settings.footer_datetime   && settings.footer &&
	                settings.footer[0] && strchr(settings.footer, '%');
	need_timer = has_title_dt || has_sub_dt || has_footer_dt;
	if (need_timer)
		fds[CLOCK_EVENTS].fd = clocktimer();

	while (running) {
		int redraw = 0, resources_changed = 0, timeout = -1, events;

		/* Draw once per batch and give timers and fingerprint results a turn. */
		for (events = 0; running && events < 64 && XPending(dpy); events++) {
			XNextEvent(dpy, &ev);
			if (ev.type == KeyPress) {
				explicit_bzero(&buf, sizeof(buf));
				num = XLookupString(&ev.xkey, buf, sizeof(buf), &ksym, 0);
				if (IsKeypadKey(ksym)) {
					if (ksym == XK_KP_Enter)
						ksym = XK_Return;
					else if (ksym >= XK_KP_0 && ksym <= XK_KP_9)
						ksym = (ksym - XK_KP_0) + XK_0;
				}
				if (IsFunctionKey(ksym) ||
				    IsKeypadKey(ksym) ||
				    IsMiscFunctionKey(ksym) ||
				    IsPFKey(ksym) ||
				    IsPrivateKeypadKey(ksym))
					continue;
				if ((ev.xkey.state & ControlMask) && ksym == XK_u)
					ksym = XK_Escape;
				switch (ksym) {
				case XK_Return:
					passwd[len] = '\0';
					errno = 0;
					if (!(inputhash = crypt(passwd, hash)))
						fprintf(stderr, "lok: crypt: %s\n",
						        strerror(errno));
					else
						running = !!strcmp(inputhash, hash);
					if (running) {
						XBell(dpy, 100);
						failure = 1;
						failcount++;
						redraw = 1;
					}
					explicit_bzero(&passwd, sizeof(passwd));
					len = 0;
					break;
				case XK_Escape:
					explicit_bzero(&passwd, sizeof(passwd));
					len = 0;
					break;
				case XK_BackSpace:
					if (len)
						passwd[--len] = '\0';
					break;
				default:
					if (num && !iscntrl((int)buf[0]) &&
					    (len + num < sizeof(passwd))) {
						memcpy(passwd + len, buf, num);
						len += num;
						alt = !alt;
					}
					break;
				}
				caps = getcaps(dpy);
				color = caps ? CAPS
				             : len ? (alt ? INPUT_ALT : INPUT)
				                   : (failure || settings.fail_on_clear) ? FAILED
				                                               : INIT;
				if (oldc != color) {
					redraw = 1;
					oldc = color;
				}
			} else if (rr.active &&
			           ev.type == rr.evbase + RRScreenChangeNotify) {
				XRRScreenChangeNotifyEvent *rre = (XRRScreenChangeNotifyEvent *)&ev;
				int rotated = rre->rotation & (RR_Rotate_90 | RR_Rotate_270);
				XRRUpdateConfiguration(&ev);
				for (s = 0; s < nscreens; s++) {
					if (locks[s]->win != rre->window)
						continue;
					resizelock(dpy, locks[s], rotated ? rre->height : rre->width,
					           rotated ? rre->width : rre->height);
					locks[s]->monitors_dirty = 1;
					break;
				}
			} else if (rr.active && ev.type == rr.evbase + RRNotify) {
				XRRNotifyEvent *notify = (XRRNotifyEvent *)&ev;
				for (s = 0; s < nscreens; s++)
					if (locks[s]->win == notify->window)
						locks[s]->monitors_dirty = 1;
			} else if (ev.type == ConfigureNotify && !ev.xconfigure.send_event &&
			           ev.xconfigure.event == ev.xconfigure.window) {
				/* RandR monitor definitions can change via a core root notification. */
				for (s = 0; s < nscreens; s++) {
					if (locks[s]->root != ev.xconfigure.window)
						continue;
					resizelock(dpy, locks[s], ev.xconfigure.width, ev.xconfigure.height);
					locks[s]->monitors_dirty = 1;
					break;
				}
			} else if (ev.type == PropertyNotify) {
				if (ev.xproperty.window == RootWindow(dpy, 0) &&
				    ev.xproperty.atom == XA_RESOURCE_MANAGER)
					resources_changed = 1;
			} else if (ev.type == Expose) {
				if (ev.xexpose.count == 0)
					for (s = 0; s < nscreens; s++)
						if (locks[s]->win == ev.xexpose.window)
							locks[s]->dirty = 1;
			} else {
				for (s = 0; s < nscreens; s++)
					XRaiseWindow(dpy, locks[s]->win);
			}
		}
		if (!running)
			break;

		if (resources_changed) {
			double scale = sessionscale(dpy);
			if (scale != ui_scale) {
				ui_scale = scale;
				redraw = 1;
			}
		}

		{
			enum fingerprint_state previous = fingerprint.state;
			int previous_fd = fingerprint.fd;
			if (fingerprint_result(&fingerprint))
				break;
			if (fingerprint_feedback &&
			    (previous != fingerprint.state || previous_fd != fingerprint.fd))
				redraw = 1;
		}
		if (need_timer && (fds[CLOCK_EVENTS].fd < 0 || (fds[CLOCK_EVENTS].revents & POLLIN))) {
			uint64_t ticks;
			char now[256];

			if (fds[CLOCK_EVENTS].fd >= 0)
				(void)read(fds[CLOCK_EVENTS].fd, &ticks, sizeof(ticks));

			if (has_title_dt) {
				fmtdatetime(now, sizeof(now), settings.title);
				if (strcmp(now, last_title)) {
					memcpy(last_title, now, sizeof(last_title));
					redraw = 1;
				}
			}
			if (has_sub_dt) {
				fmtdatetime(now, sizeof(now), settings.subtitle);
				if (strcmp(now, last_sub)) {
					memcpy(last_sub, now, sizeof(last_sub));
					redraw = 1;
				}
			}
			if (has_footer_dt) {
				fmtdatetime(now, sizeof(now), settings.footer);
				if (strcmp(now, last_footer)) {
					memcpy(last_footer, now, sizeof(last_footer));
					redraw = 1;
				}
			}
		}
		for (s = 0; s < nscreens; s++) {
			struct lock *lock = locks[s];
			if (lock->monitors_dirty) {
				refreshmonitors(dpy, lock);
				lock->monitors_dirty = 0;
				lock->dirty = 1;
			}
			if (redraw || lock->dirty) {
				drawlock(dpy, lock, oldc);
				lock->dirty = 0;
			}
		}

		/* Xlib may have buffered events while waiting for a server reply. */
		if (XEventsQueued(dpy, QueuedAlready))
			timeout = 0;
		else if (fingerprint_feedback && fingerprint.fd >= 0)
			timeout = 50;
		else if (need_timer && fds[CLOCK_EVENTS].fd < 0)
			timeout = 1000;
		fds[FP_EVENTS].fd = fingerprint.fd;
		if (poll(fds, sizeof(fds) / sizeof(fds[0]), timeout) < 0 && errno != EINTR)
			die("lok: poll: %s\n", strerror(errno));
	}
	if (fds[CLOCK_EVENTS].fd >= 0)
		close(fds[CLOCK_EVENTS].fd);
	explicit_bzero(&passwd, sizeof(passwd));
}

static struct lock *
lockscreen(Display *dpy, int screen)
{
	char curs[] = {0, 0, 0, 0, 0, 0, 0, 0};
	int i, ptgrab, kbgrab;
	struct lock *lock;
	XColor color = {
		.red = settings.background[INIT][0] * 65535 + 0.5,
		.green = settings.background[INIT][1] * 65535 + 0.5,
		.blue = settings.background[INIT][2] * 65535 + 0.5,
	};
	XSetWindowAttributes wa;
	Cursor invisible;

	if (dpy == NULL || screen < 0 || !(lock = calloc(1, sizeof(struct lock))))
		return NULL;

	lock->screen = screen;
	lock->root = RootWindow(dpy, lock->screen);
	lock->w = DisplayWidth(dpy, lock->screen);
	lock->h = DisplayHeight(dpy, lock->screen);

	if (!XAllocColor(dpy, DefaultColormap(dpy, lock->screen), &color))
		color.pixel = BlackPixel(dpy, lock->screen);

	/* init */
	wa.override_redirect = 1;
	wa.background_pixel = color.pixel;
	wa.event_mask = ExposureMask | VisibilityChangeMask;
	lock->win = XCreateWindow(dpy, lock->root, 0, 0, lock->w, lock->h,
	                          0, DefaultDepth(dpy, lock->screen),
	                          CopyFromParent,
	                          DefaultVisual(dpy, lock->screen),
	                          CWOverrideRedirect | CWBackPixel | CWEventMask,
	                          &wa);
	lock->pmap = XCreateBitmapFromData(dpy, lock->win, curs, 8, 8);
	invisible = XCreatePixmapCursor(dpy, lock->pmap, lock->pmap,
	                                &color, &color, 0, 0);
	XDefineCursor(dpy, lock->win, invisible);

	/* off-screen pixmap for tear-free double buffering */
	lock->buf = XCreatePixmap(dpy, lock->win, lock->w, lock->h,
	                          DefaultDepth(dpy, lock->screen));
	lock->bufsurf = cairo_xlib_surface_create(dpy, lock->buf,
	                                           DefaultVisual(dpy, lock->screen),
	                                           lock->w, lock->h);
	{
		XGCValues gcv;
		gcv.graphics_exposures = False;
		lock->gc = XCreateGC(dpy, lock->win, GCGraphicsExposures, &gcv);
	}

	/* Try to grab mouse pointer *and* keyboard for 600ms, else fail the lock */
	for (i = 0, ptgrab = kbgrab = -1; i < 6; i++) {
		if (ptgrab != GrabSuccess) {
			ptgrab = XGrabPointer(dpy, lock->root, False,
			                      ButtonPressMask | ButtonReleaseMask |
			                      PointerMotionMask, GrabModeAsync,
			                      GrabModeAsync, None, invisible,
			                      CurrentTime);
		}
		if (kbgrab != GrabSuccess) {
			kbgrab = XGrabKeyboard(dpy, lock->root, True,
			                       GrabModeAsync, GrabModeAsync,
			                       CurrentTime);
		}

		/* input is grabbed: we can lock the screen */
		if (ptgrab == GrabSuccess && kbgrab == GrabSuccess) {
			long root_events = SubstructureNotifyMask | StructureNotifyMask;

			XMapRaised(dpy, lock->win);
			if (rr.active)
				XRRSelectInput(dpy, lock->win, rr.event_mask);
			refreshmonitors(dpy, lock);

			if (screen == 0)
				root_events |= PropertyChangeMask;
			XSelectInput(dpy, lock->root, root_events);
			return lock;
		}

		/* retry on AlreadyGrabbed but fail on other errors */
		if ((ptgrab != AlreadyGrabbed && ptgrab != GrabSuccess) ||
		    (kbgrab != AlreadyGrabbed && kbgrab != GrabSuccess))
			break;

		usleep(100000);
	}

	/* we couldn't grab all input: fail out */
	if (ptgrab != GrabSuccess)
		fprintf(stderr, "lok: unable to grab mouse pointer for screen %d\n",
		        screen);
	if (kbgrab != GrabSuccess)
		fprintf(stderr, "lok: unable to grab keyboard for screen %d\n",
		        screen);
	cairo_surface_destroy(lock->bufsurf);
	XFreePixmap(dpy, lock->buf);
	XFreeGC(dpy, lock->gc);
	XDestroyWindow(dpy, lock->win);
	XFreePixmap(dpy, lock->pmap);
	free(lock);
	return NULL;
}

static void
unlockscreen(Display *dpy, struct lock *lock)
{
	if (dpy == NULL || lock == NULL)
		return;

	if (lock->monitors)
		XRRFreeMonitors(lock->monitors);
	cairo_surface_destroy(lock->bufsurf);
	XFreePixmap(dpy, lock->buf);
	XFreeGC(dpy, lock->gc);
	XDestroyWindow(dpy, lock->win);
	XFreePixmap(dpy, lock->pmap);
	free(lock);
}

static void
usage(void)
{
	die("usage: lok [-v] [-t title] [-s subtitle] [-b bottomtext]"
	    " [-T 0/1] [-S 0/1] [-B 0/1] [-A 0/1]"
	    " [cmd [arg ...]]\n");
}

static void
override_text(char **text, const char *override)
{
	if (override) {
		g_free(*text);
		*text = g_strdup(override);
	}
}

int
main(int argc, char **argv)
{
	struct lock **locks;
	struct passwd *pwd;
	uid_t duid;
	gid_t dgid;
	const char *hash;
	const char *title = NULL, *subtitle = NULL, *footer = NULL;
	char *authuser, *home;
	Display *dpy;
	int s, nlocks, nscreens, config_fd;
	int rr_major, rr_minor;
	int title_datetime = -1, subtitle_datetime = -1, footer_datetime = -1;
	int typing_feedback = -1;
	CARD16 dpmsstandby, dpmssuspend, dpmsoff, dpmslevel;
	BOOL dpmson = 0;
	int dpmssaved = 0;

	setlocale(LC_ALL, "");

	ARGBEGIN {
	case 'v':
		puts("lok-"VERSION);
		return 0;
	case 't':
		title = EARGF(usage());
		break;
	case 's':
		subtitle = EARGF(usage());
		break;
	case 'b':
		footer = EARGF(usage());
		break;
	case 'T':
		title_datetime = !!atoi(EARGF(usage()));
		break;
	case 'S':
		subtitle_datetime = !!atoi(EARGF(usage()));
		break;
	case 'B':
		footer_datetime = !!atoi(EARGF(usage()));
		break;
	case 'A':
		typing_feedback = !!atoi(EARGF(usage()));
		break;
	default:
		usage();
	} ARGEND

	/* Capture the invoking account before looking up the drop identity. */
	if (!(pwd = getpwuid(getuid())) || !(authuser = strdup(pwd->pw_name)) ||
	    !(home = strdup(pwd->pw_dir)))
		die("lok: cannot preserve invoking user\n");

	if (!(pwd = getpwnam("nobody")) || pwd->pw_uid == 0 || pwd->pw_gid == 0)
		die("lok: need an unprivileged nobody account\n");
	duid = pwd->pw_uid;
	dgid = pwd->pw_gid;

#ifdef __linux__
	dontkillme();
#endif

	/* the password buffer must never hit swap */
	if (mlockall(MCL_CURRENT) < 0)
		fprintf(stderr, "lok: mlockall: %s\n", strerror(errno));

	/* Fork before loading the hash or opening X: neither reaches PAM. */
	fingerprint_prepare(&fingerprint, authuser);
	free(authuser);
	atexit(stopfingerprint);

	config_fd = settings_open(home);
	free(home);

	hash = gethash();
	errno = 0;
	if (!crypt("", hash))
		die("lok: crypt: %s\n", strerror(errno));

	if (!(dpy = XOpenDisplay(NULL)))
		die("lok: cannot open display\n");

	/* drop privileges */
	if (setgroups(0, NULL) < 0)
		die("lok: setgroups: %s\n", strerror(errno));
	if (setgid(dgid) < 0)
		die("lok: setgid: %s\n", strerror(errno));
	if (setuid(duid) < 0)
		die("lok: setuid: %s\n", strerror(errno));

	/* check for Xrandr support */
	rr.active = XRRQueryExtension(dpy, &rr.evbase, &rr.errbase);
	rr.event_mask = RRScreenChangeNotifyMask;
	if (rr.active && XRRQueryVersion(dpy, &rr_major, &rr_minor)) {
		if (rr_major > 1 || (rr_major == 1 && rr_minor >= 2))
			rr.event_mask |= RRCrtcChangeNotifyMask | RROutputChangeNotifyMask;
		rr.monitor_support = rr_major > 1 || (rr_major == 1 && rr_minor >= 5);
		if (rr.monitor_support)
			rr.event_mask |= RRResourceChangeNotifyMask;
	}

	if (!settings_load(&settings, config_fd, dpy))
		die("lok: invalid embedded config.ini\n");
	if (!settings.fingerprint_enabled)
		fingerprint_stop(&fingerprint);
	else if (fingerprint.fd < 0)
		fprintf(stderr, "lok: fingerprint worker unavailable; use password\n");

	if (!subtitle && settings.fingerprint_enabled)
		subtitle = settings.fingerprint_subtitle;
	override_text(&settings.subtitle, subtitle);
	override_text(&settings.title, title);
	override_text(&settings.footer, footer);
	if (title_datetime >= 0)
		settings.title_datetime = title_datetime;
	if (subtitle_datetime >= 0)
		settings.subtitle_datetime = subtitle_datetime;
	if (footer_datetime >= 0)
		settings.footer_datetime = footer_datetime;
	if (typing_feedback >= 0)
		settings.typing_background_feedback = typing_feedback;

	/* get number of screens in display "dpy" and blank them */
	nscreens = ScreenCount(dpy);
	if (!(locks = calloc(nscreens, sizeof(struct lock *))))
		die("lok: out of memory\n");
	for (nlocks = 0, s = 0; s < nscreens; s++) {
		if ((locks[s] = lockscreen(dpy, s)) != NULL)
			nlocks++;
		else
			break;
	}
	/* did we manage to lock everything? */
	if (nlocks != nscreens)
		return 1;

	/* turn the monitor off after the configured timeout */
	if (settings.monitor_timeout > 0 && DPMSCapable(dpy)) {
		DPMSGetTimeouts(dpy, &dpmsstandby, &dpmssuspend, &dpmsoff);
		DPMSInfo(dpy, &dpmslevel, &dpmson);
		if (!dpmson)
			DPMSEnable(dpy);
		DPMSSetTimeouts(dpy, settings.monitor_timeout, settings.monitor_timeout,
		                settings.monitor_timeout);
		dpmssaved = 1;
	}

	/* Put up a complete frame before the post-lock command can suspend us. */
	ui_scale = sessionscale(dpy);
	caps = getcaps(dpy);
	for (s = 0; s < nscreens; s++)
		drawlock(dpy, locks[s], caps ? CAPS : INIT);
	XSync(dpy, 0);

	/* run post-lock command */
	if (argc > 0) {
		switch (fork()) {
		case -1:
			die("lok: fork failed: %s\n", strerror(errno));
		case 0:
			if (fingerprint.fd >= 0)
				close(fingerprint.fd);
			if (close(ConnectionNumber(dpy)) < 0)
				die("lok: close: %s\n", strerror(errno));
			execvp(argv[0], argv);
			fprintf(stderr, "lok: execvp %s: %s\n",
			        argv[0], strerror(errno));
			_exit(1);
		}
	}

	/* All screens are locked and the post-lock child has no auth socket. */
	fingerprint_start(&fingerprint, settings.show_fingerprint_icon);

	/* Wait for either password or confirmed fingerprint success. */
	readpw(dpy, locks, nscreens, hash);

	/* Release the reader and reap workers before removing any lock. */
	fingerprint_stop(&fingerprint);

	/* authentication ok, unlock everything and quit */
	if (dpmssaved) {
		DPMSSetTimeouts(dpy, dpmsstandby, dpmssuspend, dpmsoff);
		if (!dpmson)
			DPMSDisable(dpy);
	}
	for (s = 0; s < nscreens; s++)
		unlockscreen(dpy, locks[s]);
	free(locks);
	XCloseDisplay(dpy);

	return 0;
}

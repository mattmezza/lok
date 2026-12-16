/* Check that the already mapped lock window follows Xft.dpi changes. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

static int
content_width(Display *dpy)
{
	int width = DisplayWidth(dpy, 0), height = DisplayHeight(dpy, 0);
	int left = width, right = -1;
	XImage *image = XGetImage(dpy, RootWindow(dpy, 0), 0, height / 4,
	                         width, height / 2, AllPlanes, ZPixmap);
	if (!image)
		return 0;

	/* The middle half contains the prompt, with the footer below it. */
	unsigned long background = XGetPixel(image, 0, 0);
	for (int y = 0; y < image->height; y++) {
		for (int x = 0; x < image->width; x++) {
			if (XGetPixel(image, x, y) == background)
				continue;
			if (x < left)
				left = x;
			if (x > right)
				right = x;
		}
	}
	XDestroyImage(image);
	return right < left ? 0 : right - left + 1;
}

static void
check_width(Display *dpy, const char *resource, int baseline, double scale)
{
	int width = 0;
	Window root = RootWindow(dpy, 0);

	if (resource)
		XChangeProperty(dpy, root, XA_RESOURCE_MANAGER, XA_STRING, 8,
		                PropModeReplace, (const unsigned char *)resource, strlen(resource));
	else
		XDeleteProperty(dpy, root, XA_RESOURCE_MANAGER);
	XFlush(dpy);
	for (int i = 0; i < 40; i++) {
		width = content_width(dpy);
		if (width >= baseline * (scale - 0.06) && width <= baseline * (scale + 0.06))
			return;
		usleep(50000);
	}
	fprintf(stderr, "FAIL: %s gave a prompt width of %d px; expected about %.0f px\n",
	        resource ? resource : "Removing Xft.dpi", width, baseline * scale);
	exit(1);
}

int
main(void)
{
	Display *dpy = XOpenDisplay(NULL);
	int baseline = dpy ? content_width(dpy) : 0;

	if (!baseline) {
		fputs("FAIL: no baseline lock screen content\n", stderr);
		return 1;
	}
	check_width(dpy, "Xft.dpi:\t144.5", baseline, 144.5 / 96.0);
	check_width(dpy, "Xft.dpi: 192dpi", baseline, 1);
	check_width(dpy, "Xft.dpi: 192", baseline, 2);
	check_width(dpy, NULL, baseline, 1);
	XCloseDisplay(dpy);
	puts("PASS: session DPI redraw and fallback");
	return 0;
}

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "fingerprint.h"
#include <gio/gio.h>

#ifndef FP_TIMEOUT
#define FP_TIMEOUT 40
#endif
#ifndef FP_RETRY
#define FP_RETRY 3
#endif

/* Advisory UI signals never participate in the PAM success channel. */
static GDBusConnection *monitor_bus;
static GCancellable *monitor_cancel;
static guint monitor_subscription;
static gint64 failed_until, reading_until;
static gboolean finger_present;

/* Keep a short contact pulse visible even if press/release arrive together. */
static void
sensor_properties(GVariant *changed)
{
	gboolean present;
	if (!g_variant_lookup(changed, "finger-present", "b", &present))
		return;
	if (present && !finger_present) {
		reading_until = g_get_monotonic_time() + 250 * 1000;
		failed_until = 0;
	}
	finger_present = present;
}

static void
sensor_changed(GDBusConnection *bus, const gchar *sender, const gchar *path,
               const gchar *interface, const gchar *signal, GVariant *parameters,
               gpointer data)
{
	(void)bus; (void)sender; (void)path; (void)interface; (void)data;
	if (!strcmp(signal, "PropertiesChanged")) {
		const gchar *iface;
		GVariant *changed, *invalid;
		g_variant_get(parameters, "(&s@a{sv}@as)", &iface, &changed, &invalid);
		if (!strcmp(iface, "net.reactivated.Fprint.Device"))
			sensor_properties(changed);
		g_variant_unref(changed);
		g_variant_unref(invalid);
	} else if (!strcmp(signal, "VerifyStatus")) {
		const gchar *status;
		gboolean done;
		g_variant_get(parameters, "(&sb)", &status, &done);
		if (strcmp(status, "verify-match")) {
			failed_until = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
			finger_present = FALSE;
			reading_until = 0;
		}
	}
}

#ifndef FP_NO_MONITOR
static void
monitor_properties_ready(GObject *source, GAsyncResult *result, gpointer data)
{
	g_autoptr(GCancellable) cancel = data;
	g_autoptr(GVariant) properties =
		g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
	if (properties && !g_cancellable_is_cancelled(cancel)) {
		g_autoptr(GVariant) changed = NULL;
		g_variant_get(properties, "(@a{sv})", &changed);
		sensor_properties(changed);
	}
}

static void
monitor_device_ready(GObject *source, GAsyncResult *result, gpointer data)
{
	g_autoptr(GCancellable) cancel = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply =
		g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	const gchar *path;

	if (g_cancellable_is_cancelled(cancel))
		return;
	if (!reply) {
		g_warning("lok: fingerprint feedback unavailable: %s", error->message);
		g_clear_object(&monitor_bus);
		return;
	}
	g_variant_get(reply, "(&o)", &path);
	monitor_subscription = g_dbus_connection_signal_subscribe(monitor_bus,
	        "net.reactivated.Fprint", NULL, NULL, path, NULL,
	        G_DBUS_SIGNAL_FLAGS_NONE, sensor_changed, NULL, NULL);
	/* Subscribe first, then take a snapshot to cover already-present fingers. */
	g_dbus_connection_call(monitor_bus, "net.reactivated.Fprint",
	        path, "org.freedesktop.DBus.Properties", "GetAll",
	        g_variant_new("(s)", "net.reactivated.Fprint.Device"),
	        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 1000, cancel,
	        monitor_properties_ready, g_object_ref(cancel));
}

static void
monitor_bus_ready(GObject *source, GAsyncResult *result, gpointer data)
{
	g_autoptr(GCancellable) cancel = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDBusConnection) bus = g_bus_get_finish(result, &error);

	if (g_cancellable_is_cancelled(cancel))
		return;
	if (!bus) {
		g_warning("lok: fingerprint feedback unavailable: %s", error->message);
		return;
	}
	monitor_bus = g_steal_pointer(&bus);
	g_dbus_connection_call(monitor_bus, "net.reactivated.Fprint",
	        "/net/reactivated/Fprint/Manager", "net.reactivated.Fprint.Manager",
	        "GetDefaultDevice", NULL, G_VARIANT_TYPE("(o)"),
	        G_DBUS_CALL_FLAGS_NONE, 1000, cancel, monitor_device_ready,
	        g_object_ref(cancel));
}
#endif

static void
monitor_start(void)
{
#ifndef FP_NO_MONITOR
	monitor_cancel = g_cancellable_new();
	g_bus_get(G_BUS_TYPE_SYSTEM, monitor_cancel, monitor_bus_ready,
	          g_object_ref(monitor_cancel));
#endif
}

static time_t
now(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		_exit(1);
	return ts.tv_sec;
}

static void
reap(pid_t pid)
{
	int status;
	/* The child has default signals and is ours until reaped. */
	kill(pid, SIGKILL);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
}

static void
supervise(int fd, const char *username)
{
	struct pollfd pfd = { fd, POLLIN, 0 };
	pid_t attempt = -1;
	time_t deadline = 0, retry = 0;
	int rc, status;
	char command;

	/* Only the fixed start command is accepted; EOF means cancel. No PAM
	 * work occurs until the parent confirms all X screens are locked. */
	do { rc = poll(&pfd, 1, -1); } while (rc < 0 && errno == EINTR);
	if (rc <= 0 || recv(fd, &command, 1, 0) != 1 || command != 'S')
		_exit(1);
	for (;;) {
		pfd.revents = 0;
		rc = poll(&pfd, 1, 100);
		if ((rc < 0 && errno != EINTR) ||
		    (rc > 0 && pfd.revents))
			break; /* EOF, error, or any further command cancels. */
		if (attempt > 0) {
			rc = waitpid(attempt, &status, WNOHANG);
			if (rc == attempt) {
				attempt = -1;
				if (now() < deadline && WIFEXITED(status) &&
				    WEXITSTATUS(status) == 0) {
					command = 'Y';
					(void)send(fd, &command, 1, MSG_NOSIGNAL);
					break;
				}
				command = 'F';
				(void)send(fd, &command, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
				retry = now() + FP_RETRY;
			} else if (rc < 0 || now() >= deadline) {
				reap(attempt);
				attempt = -1;
				command = 'F';
				(void)send(fd, &command, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
				retry = now() + FP_RETRY;
			}
		}
		if (attempt < 0 && now() >= retry) {
			attempt = fork();
			if (attempt == 0) {
				close(fd); /* PAM cannot send an unlock message. */
#ifdef LOK_PAM_HELPER
				/* Host PAM modules need the host's dynamic loader. */
				char *const args[] = { LOK_PAM_HELPER, (char *)username, NULL };
				char *const env[] = { NULL };
				execve(LOK_PAM_HELPER, args, env);
				_exit(1);
#else
				_exit(fingerprint_authenticate(username) ? 0 : 1);
#endif
			}
			if (attempt < 0)
				retry = now() + FP_RETRY;
			else
				deadline = now() + FP_TIMEOUT;
		}
	}
	if (attempt > 0)
		reap(attempt);
	close(fd);
	_exit(0);
}

int
fingerprint_prepare(struct fingerprint *fp, const char *username)
{
	int sockets[2];
	struct sigaction sa = { .sa_handler = SIG_DFL };
	fp->fd = -1;
	fp->pid = -1;
	fp->state = FP_WAITING;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets))
		return 0;
	fp->pid = fork();
	if (fp->pid == 0) {
		close(sockets[0]);
		/* A setuid launch has the caller's real UID. Make the privileged
		 * supervisor root-owned in all UID slots so that caller processes
		 * cannot signal it and strand its PAM child. */
		if (geteuid() == 0 && setresuid(0, 0, 0) < 0)
			_exit(1);
		if (prctl(PR_SET_DUMPABLE, 0) < 0)
			_exit(1);
		/* Terminal signals target the locker, whose socket closure cancels
		 * us. Ignore those here so the supervisor can always reap PAM. */
		setsid();
		sigemptyset(&sa.sa_mask);
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);
		sigaction(SIGCHLD, &sa, NULL);
		supervise(sockets[1], username);
	}
	close(sockets[1]);
	if (fp->pid < 0) {
		close(sockets[0]);
		return 0;
	}
	fp->fd = sockets[0];
	return 1;
}

void
fingerprint_start(struct fingerprint *fp, int show_feedback)
{
	char command = 'S';
	if (fp->fd >= 0 && send(fp->fd, &command, 1, MSG_NOSIGNAL) != 1)
		fingerprint_stop(fp);
	if (show_feedback && fp->fd >= 0)
		monitor_start();
}

int
fingerprint_result(struct fingerprint *fp)
{
	char result;
	ssize_t n;
	while (g_main_context_pending(NULL))
		g_main_context_iteration(NULL, FALSE);
	fp->state = g_get_monotonic_time() < failed_until ? FP_FAILED :
	            (finger_present || g_get_monotonic_time() < reading_until) ?
	            FP_READING : FP_WAITING;
	if (fp->fd < 0)
		return 0;
	n = recv(fp->fd, &result, 1, MSG_DONTWAIT);
	if (n == 1 && result == 'F') {
		failed_until = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
		finger_present = FALSE;
		reading_until = 0;
		fp->state = FP_FAILED;
		return 0;
	}
	if (n == 1 && result == 'Y')
		return 1;
	if (n == 0 || n > 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
		fingerprint_stop(fp);
	return 0;
}

void
fingerprint_stop(struct fingerprint *fp)
{
	int status;
	if (monitor_cancel) {
		g_cancellable_cancel(monitor_cancel);
		g_clear_object(&monitor_cancel);
	}
	if (monitor_bus) {
		if (monitor_subscription)
			g_dbus_connection_signal_unsubscribe(monitor_bus, monitor_subscription);
		g_object_unref(monitor_bus);
		monitor_bus = NULL;
		monitor_subscription = 0;
	}
	if (fp->fd >= 0)
		close(fp->fd);
	fp->fd = -1;
	if (fp->pid > 0)
		while (waitpid(fp->pid, &status, 0) < 0 && errno == EINTR)
			;
	fp->pid = -1;
	finger_present = FALSE;
	failed_until = reading_until = 0;
}

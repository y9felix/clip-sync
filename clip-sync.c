#define _GNU_SOURCE

#include <arpa/inet.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "config.h"

#define ANDROID_ABSTRACT "localabstract:clip_sync"

enum {
	MSG_TEXT = 1,
	MSG_IMAGE = 2
};

struct daemon {
	const char *argv0;
	const char *sock_path;
	char *buf;
	uint64_t last_hash;
	uint64_t android_retry;
	uint64_t paste_retry;
	pid_t paste_pid;
	pid_t bridge_pid;
	int srv_fd;
	int android_fd;
	int port;
	int backoff;
	char ip[64];
};

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t sigchld;

static int
min(int a, int b)
{
	return (a < b) ? a : b;
}

static uint64_t
monoms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint64_t
fnv1a(uint8_t type, const char *s, size_t len)
{
	uint64_t h;
	size_t i;

	h = 14695981039346656037ULL;
	h ^= type;
	h *= 1099511628211ULL;
	for (i = 0; i < len; i++) {
		h ^= (uint8_t)s[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static int
write_all(int fd, const void *buf, size_t len)
{
	const char *p;
	ssize_t n;

	p = buf;
	while (len) {
		if ((n = write(fd, p, len)) < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int
read_exact(int fd, void *buf, size_t len)
{
	char *p;
	ssize_t n;

	p = buf;
	while (len) {
		if ((n = read(fd, p, len)) < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static ssize_t
read_limited(int fd, char *buf, size_t cap)
{
	size_t len = 0;
	ssize_t n;
	char extra;

	while (len < cap) {
		if ((n = read(fd, buf + len, cap - len)) < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return -1;
		if (!n)
			return (ssize_t)len;
		len += (size_t)n;
	}
	while ((n = read(fd, &extra, 1)) < 0 && errno == EINTR)
		continue;
	return n ? -1 : (ssize_t)len;
}

static int
send_frame(int fd, uint8_t type, const char *data, size_t len)
{
	uint8_t hdr[5];
	uint32_t netlen;

	if (fd < 0 || !len || len > CLIP_MAX)
		return 0;
	hdr[0] = type;
	netlen = htonl((uint32_t)len);
	memcpy(hdr + 1, &netlen, sizeof(netlen));
	if (write_all(fd, hdr, sizeof(hdr)) < 0)
		return -1;
	if (write_all(fd, data, len) < 0)
		return -1;
	return 0;
}

static int
recv_frame(int fd, uint8_t *type, char *buf, size_t *len)
{
	uint8_t hdr[5];
	uint32_t netlen, flen;

	if (read_exact(fd, hdr, sizeof(hdr)) < 0)
		return -1;
	if (hdr[0] != MSG_TEXT && hdr[0] != MSG_IMAGE)
		return -1;
	memcpy(&netlen, hdr + 1, sizeof(netlen));
	flen = ntohl(netlen);
	if (!flen || flen > CLIP_MAX)
		return -1;
	if (read_exact(fd, buf, flen) < 0)
		return -1;
	*type = hdr[0];
	*len = flen;
	return 0;
}

static pid_t
spawn(char *const argv[])
{
	int devnull;
	pid_t pid;

	if ((pid = fork()))
		return pid;
	signal(SIGPIPE, SIG_DFL);
	if ((devnull = open("/dev/null", O_RDWR)) >= 0) {
		dup2(devnull, 0);
		dup2(devnull, 1);
		dup2(devnull, 2);
		if (devnull > 2)
			close(devnull);
	}
	execvp(argv[0], argv);
	_exit(127);
}

static int
run_cmd(char *const argv[])
{
	int status;
	pid_t pid;

	if ((pid = spawn(argv)) < 0)
		return -1;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	return (WIFEXITED(status) && !WEXITSTATUS(status)) ? 0 : -1;
}

static ssize_t
capture_cmd(char *const argv[], char *buf, size_t cap)
{
	int p[2], status;
	pid_t pid;
	ssize_t len;

	if (pipe2(p, O_CLOEXEC) < 0)
		return -1;
	if ((pid = fork()) < 0) {
		close(p[0]);
		close(p[1]);
		return -1;
	}
	if (!pid) {
		signal(SIGPIPE, SIG_DFL);
		dup2(p[1], 1);
		close(p[0]);
		close(p[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	len = read_limited(p[0], buf, cap);
	close(p[0]);
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		return -1;
	return len;
}

static void
kill_wait(pid_t *pid)
{
	pid_t ch;
	int i;

	if (*pid <= 0)
		return;
	kill(*pid, SIGTERM);
	for (i = 0; i < 10; i++) {
		ch = waitpid(*pid, NULL, WNOHANG);
		if (ch > 0 || (ch < 0 && errno == ECHILD)) {
			*pid = -1;
			return;
		}
		poll(NULL, 0, 10);
	}
	kill(*pid, SIGKILL);
	while (waitpid(*pid, NULL, 0) < 0) {
		if (errno != EINTR)
			break;
	}
	*pid = -1;
}

static void
on_signal(int sig)
{
	if (sig == SIGCHLD)
		sigchld = 1;
	else
		running = 0;
}

static void
disconnect_android(struct daemon *d)
{
	if (d->android_fd >= 0) {
		close(d->android_fd);
		d->android_fd = -1;
	}
	kill_wait(&d->bridge_pid);
	d->last_hash = 0;
	d->android_retry = monoms() + (uint64_t)d->backoff;
	d->backoff = min(d->backoff * 2, BACKOFF_MAX);
}

static void
reap_children(struct daemon *d)
{
	pid_t ch;

	while ((ch = waitpid(-1, NULL, WNOHANG)) > 0) {
		if (ch == d->paste_pid) {
			d->paste_pid = -1;
			d->paste_retry = monoms() + BACKOFF_INIT;
		} else if (ch == d->bridge_pid) {
			d->bridge_pid = -1;
			disconnect_android(d);
		}
	}
}

static void
start_paste(struct daemon *d)
{
	char *args[5];

	if (d->paste_pid > 0)
		return;
	args[0] = "wl-paste";
	args[1] = "-w";
	args[2] = (char *)d->argv0;
	args[3] = "-W";
	args[4] = NULL;
	if ((d->paste_pid = spawn(args)) < 0)
		d->paste_retry = monoms() + BACKOFF_INIT;
}

static int
probe_device(const char *ip, int port)
{
	struct sockaddr_in addr;
	struct pollfd pfd;
	socklen_t len;
	int soerr, fd, r;
	int ret = -1;

	if ((fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &addr.sin_addr) <= 0)
		goto close_fd;
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
		ret = 0;
		goto close_fd;
	}
	if (errno != EINPROGRESS)
		goto close_fd;
	pfd.fd = fd;
	pfd.events = POLLOUT;
	while ((r = poll(&pfd, 1, PROBE_TIMEOUT)) < 0 && errno == EINTR)
		continue;
	if (r <= 0)
		goto close_fd;
	len = sizeof(soerr);
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len) == 0 && !soerr)
		ret = 0;
close_fd:
	close(fd);
	return ret;
}

static int
start_bridge(struct daemon *d)
{
	char spec[80];
	char fwd[32];
	char *conn_args[4];
	char *fwd_args[5];
	char *bridge_args[4];

	if (probe_device(d->ip, d->port) < 0)
		return -1;
	snprintf(spec, sizeof(spec), "%s:%d", d->ip, d->port);
	conn_args[0] = "adb";
	conn_args[1] = "connect";
	conn_args[2] = spec;
	conn_args[3] = NULL;
	if (run_cmd(conn_args) < 0)
		return -1;
	snprintf(fwd, sizeof(fwd), "tcp:%d", ANDROID_PORT);
	fwd_args[0] = "adb";
	fwd_args[1] = "forward";
	fwd_args[2] = fwd;
	fwd_args[3] = ANDROID_ABSTRACT;
	fwd_args[4] = NULL;
	if (run_cmd(fwd_args) < 0)
		return -1;
	bridge_args[0] = "adb";
	bridge_args[1] = "shell";
	bridge_args[2] = BRIDGE_CMD;
	bridge_args[3] = NULL;
	if ((d->bridge_pid = spawn(bridge_args)) < 0)
		return -1;
	return 0;
}

static int
dial_bridge(void)
{
	struct sockaddr_in addr;
	struct timeval tv;
	struct pollfd pfd;
	char b;
	int i, s, r;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(ANDROID_PORT);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	for (i = 0; i < CONNECT_RETRIES; i++) {
		if ((s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
			return -1;
		if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
			close(s);
			return -1;
		}
		pfd.fd = s;
		pfd.events = POLLIN;
		while ((r = poll(&pfd, 1, HANDSHAKE_TIMEOUT)) < 0 && errno == EINTR)
			continue;
		if (r > 0 && recv(s, &b, 1, MSG_PEEK) <= 0) {
			close(s);
			poll(NULL, 0, 100);
			continue;
		}
		tv.tv_sec = SOCKET_TIMEOUT;
		tv.tv_usec = 0;
		setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		return s;
	}
	return -1;
}

static void
connect_android(struct daemon *d)
{
	int fd;

	if (d->bridge_pid <= 0) {
		if (start_bridge(d) < 0)
			disconnect_android(d);
		else
			d->android_retry = monoms() + 150;
		return;
	}
	if ((fd = dial_bridge()) < 0) {
		disconnect_android(d);
		return;
	}
	d->android_fd = fd;
	d->backoff = BACKOFF_INIT;
	d->android_retry = 0;
}

static void
wl_copy(uint8_t type, const char *data, size_t len)
{
	int p[2];
	pid_t pid;

	if (pipe2(p, O_CLOEXEC) < 0)
		return;
	if (!(pid = fork())) {
		signal(SIGPIPE, SIG_DFL);
		dup2(p[0], 0);
		close(p[0]);
		close(p[1]);
		if (type == MSG_IMAGE)
			execlp("wl-copy", "wl-copy", "-t", "image/png", (char *)NULL);
		else
			execlp("wl-copy", "wl-copy", (char *)NULL);
		_exit(127);
	}
	close(p[0]);
	if (pid > 0)
		write_all(p[1], data, len);
	close(p[1]);
}

static void
handle_push(struct daemon *d)
{
	struct timeval tv;
	uint64_t h;
	size_t len;
	uint8_t type;
	int cfd, ok;

	if ((cfd = accept4(d->srv_fd, NULL, NULL, SOCK_CLOEXEC)) < 0)
		return;
	tv.tv_sec = PUSH_TIMEOUT;
	tv.tv_usec = 0;
	setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	ok = recv_frame(cfd, &type, d->buf, &len);
	close(cfd);
	if (ok < 0)
		return;
	h = fnv1a(type, d->buf, len);
	if (h == d->last_hash || d->android_fd < 0)
		return;
	if (send_frame(d->android_fd, type, d->buf, len) < 0)
		disconnect_android(d);
	else
		d->last_hash = h;
}

static void
handle_android(struct daemon *d)
{
	uint64_t h;
	size_t len;
	uint8_t type;

	if (recv_frame(d->android_fd, &type, d->buf, &len) < 0) {
		disconnect_android(d);
		return;
	}
	h = fnv1a(type, d->buf, len);
	if (h != d->last_hash) {
		d->last_hash = h;
		wl_copy(type, d->buf, len);
	}
}

static int
next_timeout(const struct daemon *d, uint64_t now)
{
	int timeout = -1;
	int t;

	if (d->android_fd < 0)
		timeout = (now >= d->android_retry) ? 0 : (int)(d->android_retry - now);
	if (d->paste_pid < 0) {
		t = (now >= d->paste_retry) ? 0 : (int)(d->paste_retry - now);
		timeout = (timeout < 0) ? t : min(timeout, t);
	}
	return timeout;
}

static int
listen_sock(const char *path)
{
	struct sockaddr_un addr;
	mode_t oldmask;
	int fd;

	unlink(path);
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) < 0)
		err(1, "socket");
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	oldmask = umask(0077);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		err(1, "bind");
	umask(oldmask);
	if (listen(fd, LISTEN_BACKLOG) < 0)
		err(1, "listen");
	return fd;
}

static void
setup_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGCHLD, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
}

static int
run_daemon(struct daemon *d)
{
	struct pollfd fds[2];
	uint64_t now;
	int nfds, r, timeout;

	if (!(d->buf = malloc(CLIP_MAX)))
		err(1, "malloc");
	setup_signals();
	d->srv_fd = listen_sock(d->sock_path);

	fds[0].fd = d->srv_fd;
	fds[0].events = POLLIN;

	for (;;) {
		if (sigchld) {
			sigchld = 0;
			reap_children(d);
		}
		if (!running)
			break;
		now = monoms();
		if (d->paste_pid < 0 && now >= d->paste_retry)
			start_paste(d);
		if (d->android_fd < 0 && now >= d->android_retry) {
			connect_android(d);
			now = monoms();
		}
		nfds = 1;
		if (d->android_fd >= 0) {
			fds[1].fd = d->android_fd;
			fds[1].events = POLLIN;
			nfds = 2;
		}
		timeout = next_timeout(d, now);
		r = poll(fds, nfds, timeout);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0)
			break;
		if (fds[0].revents & POLLIN)
			handle_push(d);
		if (d->android_fd >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)))
			handle_android(d);
	}

	kill_wait(&d->paste_pid);
	disconnect_android(d);
	close(d->srv_fd);
	unlink(d->sock_path);
	free(d->buf);
	return 0;
}

static int
send_local(const char *sock_path, uint8_t type, const char *data, size_t len)
{
	struct sockaddr_un addr;
	int fd, ret;

	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}
	ret = send_frame(fd, type, data, len);
	close(fd);
	return ret;
}

static int
run_push(const char *sock_path, uint8_t type)
{
	char *buf;
	ssize_t len;
	int ret;

	if (!(buf = malloc(CLIP_MAX)))
		return -1;
	len = read_limited(0, buf, CLIP_MAX);
	if (len <= 0) {
		free(buf);
		return (len < 0) ? -1 : 0;
	}
	ret = send_local(sock_path, type, buf, (size_t)len);
	free(buf);
	return ret;
}

static const char *
pick_mime(const char *mimes, uint8_t *type)
{
	const char *p;
	const char *nl;
	size_t llen;
	int has_text = 0;

	for (p = mimes; *p != '\0'; p = (*nl != '\0') ? nl + 1 : nl) {
		if (!(nl = strchr(p, '\n')))
			nl = p + strlen(p);
		llen = (size_t)(nl - p);
		if (llen == 9 && memcmp(p, "image/png", 9) == 0) {
			*type = MSG_IMAGE;
			return "image/png";
		}
		if (llen >= 5 && memcmp(p, "text/", 5) == 0)
			has_text = 1;
		else if ((llen == 11 && memcmp(p, "UTF8_STRING", 11) == 0) ||
		    (llen == 6 && memcmp(p, "STRING", 6) == 0) ||
		    (llen == 4 && memcmp(p, "TEXT", 4) == 0))
			has_text = 1;
	}
	if (has_text) {
		*type = MSG_TEXT;
		return "text";
	}
	return NULL;
}

static int
run_watch(const char *sock_path)
{
	char mimes[4096];
	char *list_args[3];
	char *paste_args[5];
	const char *mime;
	char *buf;
	ssize_t len;
	uint8_t type;
	int devnull, ret;

	if ((devnull = open("/dev/null", O_RDONLY)) >= 0) {
		dup2(devnull, 0);
		if (devnull > 0)
			close(devnull);
	}
	list_args[0] = "wl-paste";
	list_args[1] = "-l";
	list_args[2] = NULL;
	len = capture_cmd(list_args, mimes, sizeof(mimes) - 1);
	if (len <= 0)
		return 0;
	mimes[len] = '\0';
	if (!(mime = pick_mime(mimes, &type)))
		return 0;
	if (!(buf = malloc(CLIP_MAX)))
		return -1;
	paste_args[0] = "wl-paste";
	paste_args[1] = "-n";
	paste_args[2] = "-t";
	paste_args[3] = (char *)mime;
	paste_args[4] = NULL;
	len = capture_cmd(paste_args, buf, CLIP_MAX);
	if (len <= 0) {
		free(buf);
		return 0;
	}
	ret = send_local(sock_path, type, buf, (size_t)len);
	free(buf);
	return ret;
}

static void
usage(const char *argv0)
{
	fprintf(stderr, "usage: %s [-W] [-p [-i]] [-v] [ip[:port]]\n", argv0);
	exit(1);
}

static void
parse_addr(const char *arg, char *ip, size_t ipsz, int *port, const char *argv0)
{
	struct in_addr in;
	const char *colon;
	char *end;
	long val;
	size_t iplen;

	if (*arg == '\0')
		usage(argv0);
	colon = strchr(arg, ':');
	iplen = colon ? (size_t)(colon - arg) : strlen(arg);
	if (!iplen || iplen >= ipsz)
		usage(argv0);
	memcpy(ip, arg, iplen);
	ip[iplen] = '\0';
	if (inet_pton(AF_INET, ip, &in) <= 0)
		usage(argv0);
	if (!colon)
		return;
	if (colon[1] < '0' || colon[1] > '9')
		usage(argv0);
	errno = 0;
	val = strtol(colon + 1, &end, 10);
	if (errno || *end != '\0' || val <= 0 || val > 65535)
		usage(argv0);
	*port = (int)val;
}

static void
set_sock_path(char *buf, size_t cap)
{
	const char *runtime_dir;
	int n;

	runtime_dir = getenv("XDG_RUNTIME_DIR");
	if (runtime_dir && *runtime_dir != '\0')
		n = snprintf(buf, cap, "%s/%s", runtime_dir, SOCK_NAME);
	else
		n = snprintf(buf, cap, FALLBACK_SOCK, (unsigned int)getuid());
	if (n < 0 || (size_t)n >= cap)
		errx(1, "socket path too long");
}

static void
init_daemon(struct daemon *d, const char *argv0, const char *sock_path, const char *addr)
{
	memset(d, 0, sizeof(*d));
	d->argv0 = argv0;
	d->sock_path = sock_path;
	snprintf(d->ip, sizeof(d->ip), "%s", DEFAULT_HOST);
	d->port = DEFAULT_PORT;
	d->paste_pid = -1;
	d->bridge_pid = -1;
	d->srv_fd = -1;
	d->android_fd = -1;
	d->backoff = BACKOFF_INIT;
	if (addr)
		parse_addr(addr, d->ip, sizeof(d->ip), &d->port, argv0);
}

int
main(int argc, char *argv[])
{
	struct daemon d;
	const char *argv0 = "clip-sync";
	char sock_path[sizeof(((struct sockaddr_un *)NULL)->sun_path)];
	int ch, push = 0, watch = 0;
	uint8_t push_type = MSG_TEXT;

	if (argc && argv[0])
		argv0 = argv[0];
	while ((ch = getopt(argc, argv, "ipvW")) >= 0) {
		switch (ch) {
		case 'i':
			push_type = MSG_IMAGE;
			break;
		case 'p':
			push = 1;
			break;
		case 'v':
			puts("clip-sync-" VERSION);
			return 0;
		case 'W':
			watch = 1;
			break;
		default:
			usage(argv0);
		}
	}
	argc -= optind;
	argv += optind;

	if ((!push && push_type != MSG_TEXT) || (push && (argc || watch)) || (watch && argc))
		usage(argv0);
	if (!push && !watch && argc > 1)
		usage(argv0);

	set_sock_path(sock_path, sizeof(sock_path));
	signal(SIGPIPE, SIG_IGN);
	if (push)
		return (run_push(sock_path, push_type) < 0) ? 1 : 0;
	if (watch)
		return (run_watch(sock_path) < 0) ? 1 : 0;

	init_daemon(&d, argv0, sock_path, argc ? argv[0] : NULL);
	return run_daemon(&d);
}

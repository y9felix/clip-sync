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

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t sigchld;
static pid_t pastepid = -1;
static pid_t bridgepid = -1;
static uint64_t androidretry;
static uint64_t lasthash;
static uint64_t pasteretry;
static int androidfd = -1;
static int backoff = BACKOFF_INIT;
static int targetport = DEFAULT_PORT;
static char targetip[64] = DEFAULT_HOST;
static char *argv0 = "clip-sync";
static char *recvbuf;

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
writeall(int fd, const void *buf, size_t len)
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
readexact(int fd, void *buf, size_t len)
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
readlimited(int fd, char *buf, size_t cap)
{
	size_t len = 0;
	ssize_t n;

	while (len < cap) {
		if ((n = read(fd, buf + len, cap - len)) < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return -1;
		if (!n)
			return (ssize_t)len;
		len += (size_t)n;
	}
	if (read(fd, &n, 1) > 0)
		return -1;
	return (ssize_t)len;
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
runcmd(char *const argv[])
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
capturecmd(char *const argv[], char *buf, size_t cap)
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
	len = readlimited(p[0], buf, cap);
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
killwait(pid_t *pid)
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
disconnectandroid(void)
{
	if (androidfd >= 0) {
		close(androidfd);
		androidfd = -1;
	}
	killwait(&bridgepid);
	lasthash = 0;
	androidretry = monoms() + (uint64_t)backoff;
	backoff = min(backoff * 2, BACKOFF_MAX);
}

static void
reapchildren(void)
{
	pid_t ch;

	while ((ch = waitpid(-1, NULL, WNOHANG)) > 0) {
		if (ch == pastepid) {
			pastepid = -1;
			pasteretry = monoms() + BACKOFF_INIT;
		} else if (ch == bridgepid) {
			bridgepid = -1;
			disconnectandroid();
		}
	}
}

static void
sighandler(int sig)
{
	if (sig == SIGCHLD)
		sigchld = 1;
	else
		running = 0;
}

static void
startpaste(void)
{
	char *args[5];

	if (pastepid > 0)
		return;
	args[0] = "wl-paste";
	args[1] = "-w";
	args[2] = argv0;
	args[3] = "-W";
	args[4] = NULL;
	if ((pastepid = spawn(args)) < 0)
		pasteretry = monoms() + BACKOFF_INIT;
}

static int
probedevice(const char *ip, int port)
{
	struct sockaddr_in addr;
	struct pollfd pfd;
	socklen_t len;
	int err, fd, ret = -1;

	if ((fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &addr.sin_addr) <= 0)
		goto close_fd;
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		if (errno != EINPROGRESS)
			goto close_fd;
		pfd.fd = fd;
		pfd.events = POLLOUT;
		err = 0;
		len = sizeof(err);
		if (poll(&pfd, 1, PROBE_TIMEOUT) <= 0)
			goto close_fd;
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err)
			goto close_fd;
	}
	ret = 0;
close_fd:
	close(fd);
	return ret;
}

static int
ensureadb(void)
{
	char spec[80];
	char *args[4];

	if (probedevice(targetip, targetport) < 0)
		return -1;
	snprintf(spec, sizeof(spec), "%s:%d", targetip, targetport);
	args[0] = "adb";
	args[1] = "connect";
	args[2] = spec;
	args[3] = NULL;
	return runcmd(args);
}

static int
dialandroid(const struct sockaddr_in *addr)
{
	struct timeval tv;
	struct pollfd pfd;
	char b;
	int s;

	if ((s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		return -1;
	if (connect(s, (const struct sockaddr *)addr, sizeof(*addr)) < 0) {
		close(s);
		return -1;
	}
	pfd.fd = s;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, HANDSHAKE_TIMEOUT) > 0 && recv(s, &b, 1, MSG_PEEK) <= 0) {
		close(s);
		poll(NULL, 0, 100);
		return 1;
	}
	tv.tv_sec = SOCKET_TIMEOUT;
	tv.tv_usec = 0;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	androidfd = s;
	backoff = BACKOFF_INIT;
	androidretry = 0;
	return 0;
}

static int
connectandroid(void)
{
	struct sockaddr_in addr;
	char *fwdargs[] = { "adb", "forward", ANDROID_FORWARD, ANDROID_ABSTRACT, NULL };
	char *bridgeargs[] = { "adb", "shell", BRIDGE_CMD, NULL };
	int tries, rc;

	if (bridgepid <= 0) {
		if (ensureadb() < 0) {
			disconnectandroid();
			return -1;
		}
		runcmd(fwdargs);
		if ((bridgepid = spawn(bridgeargs)) < 0) {
			disconnectandroid();
			return -1;
		}
		androidretry = monoms() + 150;
		return -1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(ANDROID_PORT);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	for (tries = 0; tries < CONNECT_RETRIES; tries++) {
		rc = dialandroid(&addr);
		if (rc == 0)
			return 0;
		if (rc < 0)
			break;
	}
	disconnectandroid();
	return -1;
}

static int
sendframe(int fd, uint8_t type, const char *data, size_t len)
{
	uint8_t hdr[5];
	uint32_t nlen;

	if (fd < 0 || !len || len > CLIP_MAX)
		return 0;
	hdr[0] = type;
	nlen = htonl((uint32_t)len);
	memcpy(hdr + 1, &nlen, sizeof(nlen));
	if (writeall(fd, hdr, sizeof(hdr)) < 0)
		return -1;
	if (writeall(fd, data, len) < 0)
		return -1;
	return 0;
}

static void
wlcopy(uint8_t type, const char *data, size_t len)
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
		writeall(p[1], data, len);
	close(p[1]);
}

static void
handlepush(int srvfd)
{
	struct timeval tv;
	uint64_t h;
	uint32_t netlen, len;
	uint8_t type;
	int cfd;

	if ((cfd = accept4(srvfd, NULL, NULL, SOCK_CLOEXEC)) < 0)
		return;
	tv.tv_sec = PUSH_TIMEOUT;
	tv.tv_usec = 0;
	setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (readexact(cfd, &type, sizeof(type)) < 0 || readexact(cfd, &netlen, sizeof(netlen)) < 0) {
		close(cfd);
		return;
	}
	len = ntohl(netlen);
	if ((type != MSG_TEXT && type != MSG_IMAGE) || !len || len > CLIP_MAX) {
		close(cfd);
		return;
	}
	if (readexact(cfd, recvbuf, len) < 0) {
		close(cfd);
		return;
	}
	close(cfd);
	h = fnv1a(type, recvbuf, len);
	if (h == lasthash || androidfd < 0)
		return;
	if (sendframe(androidfd, type, recvbuf, len) < 0)
		disconnectandroid();
	else
		lasthash = h;
}

static void
handleandroid(void)
{
	uint64_t h;
	uint32_t netlen, rlen;
	uint8_t type;

	if (readexact(androidfd, &type, sizeof(type)) < 0)
		goto disconnect;
	if (type != MSG_TEXT && type != MSG_IMAGE)
		goto disconnect;
	if (readexact(androidfd, &netlen, sizeof(netlen)) < 0)
		goto disconnect;
	rlen = ntohl(netlen);
	if (!rlen || rlen > CLIP_MAX)
		goto disconnect;
	if (readexact(androidfd, recvbuf, rlen) < 0)
		goto disconnect;
	h = fnv1a(type, recvbuf, rlen);
	if (h != lasthash) {
		lasthash = h;
		wlcopy(type, recvbuf, rlen);
	}
	return;
disconnect:
	disconnectandroid();
}

static int
calctimeout(uint64_t now)
{
	int t, timeout;

	timeout = -1;
	if (androidfd < 0)
		timeout = (now >= androidretry) ? 0 : (int)(androidretry - now);
	if (pastepid < 0) {
		t = (now >= pasteretry) ? 0 : (int)(pasteretry - now);
		timeout = (timeout < 0) ? t : min(timeout, t);
	}
	return timeout;
}

static int
daemonstep(int srvfd)
{
	struct pollfd fds[2];
	uint64_t now;
	int nfds, timeout;

	if (sigchld) {
		sigchld = 0;
		reapchildren();
	}
	if (!running)
		return 0;

	now = monoms();
	if (pastepid < 0 && now >= pasteretry)
		startpaste();
	if (androidfd < 0 && now >= androidretry) {
		connectandroid();
		now = monoms();
	}

	fds[0].fd = srvfd;
	fds[0].events = POLLIN;
	nfds = 1;
	if (androidfd >= 0) {
		fds[1].fd = androidfd;
		fds[1].events = POLLIN;
		nfds = 2;
	}

	timeout = calctimeout(now);
	if (poll(fds, nfds, timeout) < 0)
		return (errno == EINTR) ? 1 : 0;

	if (fds[0].revents & POLLIN)
		handlepush(srvfd);
	if (androidfd >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)))
		handleandroid();
	return 1;
}

static int
rundaemon(const char *sockpath)
{
	struct sigaction sa;
	struct sockaddr_un saddr;
	int srvfd;

	if (!(recvbuf = malloc(CLIP_MAX)))
		err(1, "malloc");

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &sa, NULL);

	umask(0077);

	sa.sa_handler = sighandler;
	sigaction(SIGCHLD, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	unlink(sockpath);
	if ((srvfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) < 0)
		err(1, "socket");
	memset(&saddr, 0, sizeof(saddr));
	saddr.sun_family = AF_UNIX;
	snprintf(saddr.sun_path, sizeof(saddr.sun_path), "%s", sockpath);
	if (bind(srvfd, (struct sockaddr *)&saddr, sizeof(saddr)) < 0)
		err(1, "bind");
	if (listen(srvfd, LISTEN_BACKLOG) < 0)
		err(1, "listen");

	backoff = BACKOFF_INIT;
	startpaste();
	connectandroid();

	while (daemonstep(srvfd))
		continue;

	killwait(&pastepid);
	disconnectandroid();
	close(srvfd);
	unlink(sockpath);
	free(recvbuf);
	return 0;
}

static int
sendlocal(const char *sockpath, uint8_t type, const char *data, size_t len)
{
	struct sockaddr_un addr;
	int fd, ret;

	if (!len || len > CLIP_MAX)
		return 0;
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockpath);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}
	ret = sendframe(fd, type, data, len);
	close(fd);
	return ret;
}

static int
runpush(const char *sockpath, uint8_t type)
{
	char *buf;
	ssize_t len;
	int ret;

	if (!(buf = malloc(CLIP_MAX)))
		return -1;
	len = readlimited(0, buf, CLIP_MAX);
	if (len <= 0) {
		free(buf);
		return (len < 0) ? -1 : 0;
	}
	ret = sendlocal(sockpath, type, buf, (size_t)len);
	free(buf);
	return ret;
}

static int
hasline(const char *buf, const char *target)
{
	const char *p;
	const char *nl;
	size_t tlen, llen;

	tlen = strlen(target);
	for (p = buf; *p; p = *nl ? nl + 1 : nl) {
		nl = strchr(p, '\n');
		if (!nl)
			nl = p + strlen(p);
		llen = (size_t)(nl - p);
		if (llen == tlen && !memcmp(p, target, tlen))
			return 1;
	}
	return 0;
}

static int
hastextmime(const char *buf)
{
	const char *p;
	const char *nl;
	size_t llen;

	for (p = buf; *p; p = *nl ? nl + 1 : nl) {
		nl = strchr(p, '\n');
		if (!nl)
			nl = p + strlen(p);
		llen = (size_t)(nl - p);
		if (llen >= 5 && !memcmp(p, "text/", 5))
			return 1;
		if ((llen == 11 && !memcmp(p, "UTF8_STRING", 11)) ||
		    (llen == 6 && !memcmp(p, "STRING", 6)) ||
		    (llen == 4 && !memcmp(p, "TEXT", 4)))
			return 1;
	}
	return 0;
}

static int
runwatch(const char *sockpath)
{
	char mimes[4096];
	char *listargs[] = { "wl-paste", "-l", NULL };
	char *pasteargs[] = { "wl-paste", "-n", "-t", NULL, NULL };
	char *buf;
	ssize_t len;
	uint8_t type;
	int devnull, ret;

	if ((devnull = open("/dev/null", O_RDONLY)) >= 0) {
		dup2(devnull, 0);
		if (devnull > 0)
			close(devnull);
	}
	len = capturecmd(listargs, mimes, sizeof(mimes) - 1);
	if (len <= 0)
		return 0;
	mimes[len] = '\0';
	if (hasline(mimes, "image/png")) {
		type = MSG_IMAGE;
		pasteargs[3] = "image/png";
	} else if (hastextmime(mimes)) {
		type = MSG_TEXT;
		pasteargs[3] = "text";
	} else {
		return 0;
	}
	if (!(buf = malloc(CLIP_MAX)))
		return -1;
	len = capturecmd(pasteargs, buf, CLIP_MAX);
	if (len <= 0) {
		free(buf);
		return 0;
	}
	ret = sendlocal(sockpath, type, buf, (size_t)len);
	free(buf);
	return ret;
}

static void
usage(void)
{
	fprintf(stderr, "usage: %s [-p [-i]] [-W] [-v] [ip[:port]]\n", argv0);
	exit(1);
}

static void
parseaddr(char *arg)
{
	char *colon;
	char *end;
	long val;
	int n;

	n = snprintf(targetip, sizeof(targetip), "%s", arg);
	if (n < 0 || (size_t)n >= sizeof(targetip) || !*targetip)
		usage();
	if (!(colon = strchr(targetip, ':')))
		return;
	if (colon == targetip)
		usage();
	*colon = '\0';
	errno = 0;
	val = strtol(colon + 1, &end, 10);
	if (errno || end == colon + 1 || *end || val <= 0 || val > 65535)
		usage();
	targetport = (int)val;
}

int
main(int argc, char *argv[])
{
	const char *runtimedir;
	char sockpath[sizeof(((struct sockaddr_un *)0)->sun_path)];
	int ch, n, push = 0, watch = 0;
	uint8_t pushtype = MSG_TEXT;

	if (argc && argv[0])
		argv0 = argv[0];
	while ((ch = getopt(argc, argv, "ipvW")) >= 0) {
		switch (ch) {
		case 'i':
			pushtype = MSG_IMAGE;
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
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	runtimedir = getenv("XDG_RUNTIME_DIR");
	if (runtimedir && *runtimedir)
		n = snprintf(sockpath, sizeof(sockpath), "%s/%s", runtimedir, SOCK_NAME);
	else
		n = snprintf(sockpath, sizeof(sockpath), FALLBACK_SOCK, (unsigned int)getuid());
	if (n < 0 || (size_t)n >= sizeof(sockpath))
		errx(1, "socket path too long");

	if (push) {
		if (argc || watch)
			usage();
		return (runpush(sockpath, pushtype) < 0) ? 1 : 0;
	}
	if (watch) {
		if (argc)
			usage();
		return (runwatch(sockpath) < 0) ? 1 : 0;
	}
	if (argc > 1)
		usage();
	if (argc == 1)
		parseaddr(argv[0]);

	return rundaemon(sockpath);
}

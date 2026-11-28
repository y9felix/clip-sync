#define CLIP_MAX          16777216
#define DEFAULT_HOST      "192.168.0.123"
#define DEFAULT_PORT      5555
#define ANDROID_PORT      28888
#define ANDROID_FORWARD   "tcp:28888"
#define SOCK_NAME         "clip-sync.sock"
#define FALLBACK_SOCK     "/tmp/clip-sync-%u.sock"
#define BRIDGE_PKG        "com.felix.clipsync"
#define BRIDGE_CMD        "su -c 'for p in $(pidof app_process64 app_process32 app_process); do grep -q " BRIDGE_PKG ".ClipBridge /proc/$p/cmdline 2>/dev/null && kill $p; done; CLASSPATH=$(pm path " BRIDGE_PKG " | cut -d: -f2) exec app_process / " BRIDGE_PKG ".ClipBridge'"

enum {
	BACKOFF_INIT      = 1000,
	BACKOFF_MAX       = 10000,
	PROBE_TIMEOUT     = 150,
	CONNECT_RETRIES   = 20,
	SOCKET_TIMEOUT    = 3,
	PUSH_TIMEOUT      = 2,
	HANDSHAKE_TIMEOUT = 50,
	LISTEN_BACKLOG    = 16
};

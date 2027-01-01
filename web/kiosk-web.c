/*
 * kiosk-web - small local web dashboard for Chrome Kiosk.
 * Listens on 127.0.0.1:8080 only. The admin password is required to log in.
 * Runs as root (started by systemd) because it builds ISOs and writes USB disks.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PORT 8080
#define BIND_ADDR "127.0.0.1"
#define RUN_DIR "/run/kiosk-web"
#define CONF_FILE "/etc/kiosk.conf"
#define ADMIN_FILE "/etc/kiosk-admin.conf"
#define ACTION_BIN "/usr/local/sbin/kiosk-web-run"
#define SESSION_TTL 1800
#define MAX_SESSIONS 32
#define MAX_REQ 24576

typedef struct {
	char *s;
	size_t len, cap;
} buf;

static void binit(buf *b) { b->s = NULL; b->len = 0; b->cap = 0; }

static void bfree(buf *b) { free(b->s); b->s = NULL; b->len = b->cap = 0; }

static void bneed(buf *b, size_t extra)
{
	if (b->len + extra + 1 <= b->cap)
		return;
	size_t nc = b->cap ? b->cap * 2 : 1024;
	while (nc < b->len + extra + 1)
		nc *= 2;
	char *p = realloc(b->s, nc);
	if (!p)
		return;
	b->s = p;
	b->cap = nc;
}

static void bappend(buf *b, const char *data, size_t n)
{
	bneed(b, n);
	if (!b->s || b->cap < b->len + n + 1)
		return;
	memcpy(b->s + b->len, data, n);
	b->len += n;
	b->s[b->len] = '\0';
}

static void bputs(buf *b, const char *s) { bappend(b, s, strlen(s)); }

static void bprintf(buf *b, const char *fmt, ...)
{
	char tmp[2048];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof tmp) {
		char *big = malloc((size_t)n + 1);
		if (!big)
			return;
		va_start(ap, fmt);
		vsnprintf(big, (size_t)n + 1, fmt, ap);
		va_end(ap);
		bappend(b, big, (size_t)n);
		free(big);
		return;
	}
	bappend(b, tmp, (size_t)n);
}

static void bescape(buf *b, const char *s)
{
	if (!s)
		return;
	for (; *s; s++) {
		switch (*s) {
		case '&': bputs(b, "&amp;"); break;
		case '<': bputs(b, "&lt;"); break;
		case '>': bputs(b, "&gt;"); break;
		case '"': bputs(b, "&quot;"); break;
		case '\'': bputs(b, "&#39;"); break;
		default: bappend(b, s, 1); break;
		}
	}
}

/* ---------- small helpers ---------- */

static int read_whole(const char *path, char *out, size_t outsz, size_t *outlen)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	size_t n = 0;
	while (n + 1 < outsz) {
		ssize_t r = read(fd, out + n, outsz - 1 - n);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		if (r == 0)
			break;
		n += (size_t)r;
	}
	close(fd);
	out[n] = '\0';
	if (outlen)
		*outlen = n;
	return 0;
}

/* Read KEY="value" from a shell-style config file. Returns 0 on success. */
static int get_conf(const char *path, const char *key, char *out, size_t outsz)
{
	char data[8192];
	size_t n = 0;
	if (read_whole(path, data, sizeof data, &n) != 0)
		return -1;
	size_t klen = strlen(key);
	char *p = data;
	while (*p) {
		char *line = p;
		char *nl = strchr(p, '\n');
		if (nl) {
			*nl = '\0';
			p = nl + 1;
		} else {
			p += strlen(p);
		}
		if (strncmp(line, key, klen) != 0 || line[klen] != '=')
			continue;
		char *v = line + klen + 1;
		size_t i = 0;
		if (*v == '"') {
			v++;
			while (*v && *v != '"' && i + 1 < outsz)
				out[i++] = *v++;
		} else {
			while (*v && !isspace((unsigned char)*v) && i + 1 < outsz)
				out[i++] = *v++;
		}
		out[i] = '\0';
		return 0;
	}
	return -1;
}

static void get_start_url(char *out, size_t outsz)
{
	if (get_conf(CONF_FILE, "START_URL", out, outsz) != 0 || !out[0])
		snprintf(out, outsz, "%s", "https://www.google.com/");
}

static void sleep_ms(int ms)
{
	struct timespec ts;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	nanosleep(&ts, NULL);
}

/* ---------- sessions ---------- */

typedef struct {
	int used;
	char token[65];
	char csrf[17];
	time_t last;
} session_t;

static session_t sessions[MAX_SESSIONS];

static void rand_hex(char *out, size_t bytes)
{
	unsigned char raw[64];
	if (bytes > sizeof raw)
		bytes = sizeof raw;
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0 || read(fd, raw, bytes) != (ssize_t)bytes)
		memset(raw, 0x5a, bytes);
	if (fd >= 0)
		close(fd);
	static const char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < bytes; i++) {
		out[i * 2] = hex[raw[i] >> 4];
		out[i * 2 + 1] = hex[raw[i] & 15];
	}
	out[bytes * 2] = '\0';
}

static session_t *session_new(void)
{
	time_t now = time(NULL);
	session_t *slot = NULL;
	for (int i = 0; i < MAX_SESSIONS; i++) {
		if (!sessions[i].used || sessions[i].last + SESSION_TTL < now) {
			slot = &sessions[i];
			break;
		}
		if (!slot || sessions[i].last < slot->last)
			slot = &sessions[i];
	}
	if (!slot)
		return NULL;
	memset(slot, 0, sizeof *slot);
	rand_hex(slot->token, 32);
	rand_hex(slot->csrf, 8);
	slot->used = 1;
	slot->last = now;
	return slot;
}

static session_t *session_get(const char *cookie_hdr)
{
	if (!cookie_hdr || !*cookie_hdr)
		return NULL;
	const char *p = strstr(cookie_hdr, "kiosk_session=");
	if (!p)
		return NULL;
	p += strlen("kiosk_session=");
	char tok[80];
	size_t i = 0;
	while (*p && *p != ';' && *p != ' ' && *p != '\r' && i + 1 < sizeof tok)
		tok[i++] = *p++;
	tok[i] = '\0';
	if (!i)
		return NULL;
	time_t now = time(NULL);
	for (int k = 0; k < MAX_SESSIONS; k++) {
		if (sessions[k].used && strcmp(sessions[k].token, tok) == 0) {
			if (sessions[k].last + SESSION_TTL < now) {
				sessions[k].used = 0;
				return NULL;
			}
			sessions[k].last = now;
			return &sessions[k];
		}
	}
	return NULL;
}

static void session_drop(const char *cookie_hdr)
{
	session_t *s = session_get(cookie_hdr);
	if (s)
		s->used = 0;
}

static int check_password(const char *pw)
{
	char expected[512];
	if (get_conf(ADMIN_FILE, "ADMIN_PASSWORD", expected, sizeof expected) != 0)
		return 0;
	if (!expected[0] || !pw)
		return 0;
	size_t a = strlen(pw), b = strlen(expected);
	unsigned char diff = (a != b);
	size_t n = a < b ? a : b;
	for (size_t i = 0; i < n; i++)
		diff |= (unsigned char)(pw[i] ^ expected[i]);
	return diff == 0;
}

/* ---------- HTTP ---------- */

static void send_all(int fd, const char *data, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t w = send(fd, data + off, len - off, 0);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			break;
		}
		off += (size_t)w;
	}
}

static void send_resp(int fd, int code, const char *ctype, const char *extra_hdr,
		      const char *body, size_t blen)
{
	const char *reason = "OK";
	switch (code) {
	case 200: reason = "OK"; break;
	case 204: reason = "No Content"; break;
	case 303: reason = "See Other"; break;
	case 400: reason = "Bad Request"; break;
	case 401: reason = "Unauthorized"; break;
	case 403: reason = "Forbidden"; break;
	case 404: reason = "Not Found"; break;
	case 405: reason = "Method Not Allowed"; break;
	case 413: reason = "Payload Too Large"; break;
	default: reason = "Error"; break;
	}
	char hdr[1024];
	if (!ctype)
		ctype = "text/plain; charset=utf-8";
	snprintf(hdr, sizeof hdr,
		 "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
		 "Cache-Control: no-store\r\nConnection: close\r\n%s\r\n",
		 code, reason, ctype, blen, extra_hdr ? extra_hdr : "");
	send_all(fd, hdr, strlen(hdr));
	if (blen)
		send_all(fd, body, blen);
}

static void send_html(int fd, int code, const char *extra_hdr, buf *b)
{
	send_resp(fd, code, "text/html; charset=utf-8", extra_hdr,
		  b->s ? b->s : "", b->len);
}

static void redirect_to(int fd, const char *path, const char *extra_hdr)
{
	char hdr[512];
	snprintf(hdr, sizeof hdr, "Location: %s\r\n%s", path, extra_hdr ? extra_hdr : "");
	send_resp(fd, 303, "text/plain; charset=utf-8", hdr, "See other\n", 10);
}

static void url_decode(const char *src, size_t slen, char *dst, size_t dsz)
{
	size_t i = 0, o = 0;
	while (i < slen && o + 1 < dsz) {
		char c = src[i];
		if (c == '+') {
			dst[o++] = ' ';
			i++;
		} else if (c == '%' && i + 2 < slen &&
			   isxdigit((unsigned char)src[i + 1]) &&
			   isxdigit((unsigned char)src[i + 2])) {
			char h[3] = { src[i + 1], src[i + 2], 0 };
			dst[o++] = (char)strtol(h, NULL, 16);
			i += 3;
		} else {
			dst[o++] = c;
			i++;
		}
	}
	dst[o] = '\0';
}

typedef struct {
	char key[64];
	char val[4096];
} field_t;

static int parse_form(const char *body, size_t blen, field_t *fields, int maxf)
{
	int n = 0;
	size_t pos = 0;
	while (pos <= blen && n < maxf) {
		size_t end = pos;
		while (end < blen && body[end] != '&')
			end++;
		if (end > pos) {
			size_t eq = pos;
			while (eq < end && body[eq] != '=')
				eq++;
			url_decode(body + pos, eq - pos, fields[n].key, sizeof fields[n].key);
			if (eq < end)
				url_decode(body + eq + 1, end - eq - 1, fields[n].val,
					   sizeof fields[n].val);
			else
				fields[n].val[0] = '\0';
			n++;
		}
		pos = end + 1;
	}
	return n;
}

static const char *field_get(field_t *fields, int n, const char *key)
{
	for (int i = 0; i < n; i++)
		if (strcmp(fields[i].key, key) == 0)
			return fields[i].val;
	return NULL;
}

/* ---------- job helpers ---------- */

static pid_t read_pid_file(const char *path)
{
	char tmp[32];
	if (read_whole(path, tmp, sizeof tmp, NULL) != 0)
		return -1;
	return (pid_t)strtol(tmp, NULL, 10);
}

static int job_running(void)
{
	int st;
	while (waitpid(-1, &st, WNOHANG) > 0)
		;
	if (access(RUN_DIR "/job.exit", F_OK) == 0)
		return 0;
	pid_t p = read_pid_file(RUN_DIR "/job.pid");
	if (p <= 0)
		return 0;
	if (kill(p, 0) == 0)
		return 1;
	return 0;
}

static int job_exit_code(void)
{
	char tmp[32];
	if (access(RUN_DIR "/job.exit", F_OK) != 0)
		return -1;
	if (read_whole(RUN_DIR "/job.exit", tmp, sizeof tmp, NULL) != 0)
		return -1;
	return atoi(tmp);
}

/* Start the helper as a background job. args[0] is the action name. */
static int spawn_job(char *const args[], int nargs, const char *env_p1, const char *env_p2)
{
	mkdir(RUN_DIR, 0700);
	unlink(RUN_DIR "/job.exit");
	unlink(RUN_DIR "/job.log");
	unlink(RUN_DIR "/job.pid");

	pid_t pid = fork();
	if (pid < 0)
		return -1;

	if (pid == 0) {
		setsid();
		int nullfd = open("/dev/null", O_RDONLY);
		if (nullfd >= 0) {
			dup2(nullfd, 0);
			if (nullfd > 2)
				close(nullfd);
		}
		int logfd = open(RUN_DIR "/job.log", O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (logfd >= 0) {
			dup2(logfd, 1);
			dup2(logfd, 2);
			if (logfd > 2)
				close(logfd);
		}
		if (chdir("/") != 0) {
			/* keep going; the helper uses absolute paths */
		}
		if (env_p1)
			setenv("KIOSK_P1", env_p1, 1);
		if (env_p2)
			setenv("KIOSK_P2", env_p2, 1);
		char *argv[16];
		if (nargs < 0)
			nargs = 0;
		if (nargs > 14)
			nargs = 14;
		argv[0] = (char *)ACTION_BIN;
		for (int i = 0; i < nargs; i++)
			argv[i + 1] = args[i];
		argv[nargs + 1] = NULL;
		execv(ACTION_BIN, argv);
		_exit(127);
	}
	char tmp[32];
	snprintf(tmp, sizeof tmp, "%ld\n", (long)pid);
	int fd = open(RUN_DIR "/job.pid", O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) {
		if (write(fd, tmp, strlen(tmp)) < 0) {
			/* job still runs; the status page will show no exit status */
		}
		close(fd);
	}
	return 0;
}

/* Run a helper synchronously and collect its output. */
static int run_output(char *const argv[], buf *out)
{
	int pfd[2];
	if (pipe(pfd) != 0)
		return -1;
	pid_t pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], 1);
		dup2(pfd[1], 2);
		if (pfd[1] > 2)
			close(pfd[1]);
		int nullfd = open("/dev/null", O_RDONLY);
		if (nullfd >= 0) {
			dup2(nullfd, 0);
			if (nullfd > 2)
				close(nullfd);
		}
		execv(ACTION_BIN, argv);
		_exit(127);
	}
	close(pfd[1]);
	char tmp[1024];
	for (;;) {
		ssize_t r = read(pfd[0], tmp, sizeof tmp);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0)
			break;
		if (out->len < 65536)
			bappend(out, tmp, (size_t)r);
	}
	close(pfd[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

/* ---------- HTML ---------- */

static const char *STYLE =
	"body{margin:0;background:#f2f4f7;color:#1c2430;font:16px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}"
	".wrap{max-width:820px;margin:0 auto;padding:20px 16px 48px}"
	"h1{font-size:24px;margin:8px 0 2px}h2{font-size:18px;margin:0 0 8px}"
	".sub{color:#5a6675;margin:0 0 18px;font-size:14px}"
	".card{background:#fff;border:1px solid #d9dee5;border-radius:10px;padding:16px 18px;margin:0 0 14px}"
	".card p{margin:0 0 10px}.muted{color:#5a6675;font-size:14px}"
	"label{display:block;font-weight:600;margin:10px 0 4px}"
	"input[type=text],input[type=password]{width:100%;box-sizing:border-box;padding:9px 10px;border:1px solid #aab4c0;border-radius:6px;font:inherit}"
	"input[type=checkbox]{margin-right:6px}"
	".check{font-weight:400;display:flex;align-items:center;gap:2px;margin:10px 0}"
	"button{background:#1a5fb4;color:#fff;border:0;border-radius:6px;padding:9px 16px;font:inherit;font-weight:600;cursor:pointer;margin-top:10px}"
	"button.danger{background:#b42318}button.plain{background:#5a6675}"
	"pre{background:#101418;color:#e6edf3;padding:12px;border-radius:6px;overflow:auto;font-size:13px;white-space:pre-wrap;word-break:break-word}"
	".err{background:#fde8e7;border:1px solid #f1a7a0;color:#8a1c12;padding:10px 12px;border-radius:6px;margin:0 0 12px}"
	".ok{background:#e7f6ec;border:1px solid #9fd6b0;color:#125c2a;padding:10px 12px;border-radius:6px;margin:0 0 12px}"
	".row{display:flex;gap:10px;flex-wrap:wrap;align-items:center}.row form{margin:0}"
	"a{color:#1a5fb4}";

static void page_head_refresh(buf *b, const char *title, int refresh)
{
	bputs(b, "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
		 "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">");
	if (refresh)
		bputs(b, "<meta http-equiv=\"refresh\" content=\"2\">");
	bprintf(b, "<title>%s</title><style>%s</style></head><body><div class=\"wrap\">",
		title, STYLE);
}

static void page_head(buf *b, const char *title)
{
	page_head_refresh(b, title, 0);
}

static void page_foot(buf *b)
{
	bputs(b, "</div></body></html>");
}

static void render_login(int fd, const char *error)
{
	buf b;
	binit(&b);
	page_head(&b, "Chrome Kiosk dashboard - login");
	bputs(&b, "<h1>Chrome Kiosk dashboard</h1>"
		  "<p class=\"sub\">This page works only on this computer (127.0.0.1:8080).</p>");
	if (error)
		bprintf(&b, "<div class=\"err\">%s</div>", error);
	bputs(&b, "<div class=\"card\"><h2>Admin login</h2>"
		  "<p class=\"muted\">Type the admin password to see the controls.</p>"
		  "<form method=\"post\" action=\"/login\">"
		  "<label for=\"pw\">Admin password</label>"
		  "<input id=\"pw\" type=\"password\" name=\"password\" autocomplete=\"current-password\" autofocus required>"
		  "<button type=\"submit\">Log in</button></form></div>");
	page_foot(&b);
	send_html(fd, error ? 401 : 200, NULL, &b);
	bfree(&b);
}

static void render_dashboard(int fd, session_t *sess)
{
	char url[2048];
	get_start_url(url, sizeof url);
	buf b, usb;
	binit(&b);
	binit(&usb);

	char *usb_argv[] = { (char *)ACTION_BIN, (char *)"usb-list", NULL };
	run_output(usb_argv, &usb);

	page_head(&b, "Chrome Kiosk dashboard");
	bputs(&b, "<div class=\"row\" style=\"justify-content:space-between\">"
		  "<div><h1>Chrome Kiosk dashboard</h1></div>"
		  "<form method=\"post\" action=\"/logout\"><button class=\"plain\" type=\"submit\">Log out</button></form>"
		  "</div>");
	bputs(&b, "<p class=\"sub\">Changes are saved on the USB stick. This page listens on 127.0.0.1:8080 only.</p>");

	/* 1. startup website */
	bputs(&b, "<div class=\"card\"><h2>1. Set the startup website</h2>");
	bputs(&b, "<p class=\"muted\">Current website: <strong>");
	bescape(&b, url);
	bputs(&b, "</strong></p>");
	bputs(&b, "<form method=\"post\" action=\"/action\">");
	bprintf(&b, "<input type=\"hidden\" name=\"csrf\" value=\"%s\">", sess->csrf);
	bputs(&b, "<input type=\"hidden\" name=\"action\" value=\"set-url\">"
		  "<label for=\"url\">Website address</label>"
		  "<input id=\"url\" type=\"text\" name=\"url\" placeholder=\"https://example.com/\" value=\"");
	bescape(&b, url);
	bputs(&b, "\" required>"
		  "<label class=\"check\"><input type=\"checkbox\" name=\"restart\" value=\"1\">Restart Chrome now to open the new website</label>"
		  "<button type=\"submit\">Save website</button></form></div>");

	/* 2. save */
	bputs(&b, "<div class=\"card\"><h2>2. Save all changes now</h2>"
		  "<p class=\"muted\">Copies all changes to the USB storage partition right away. The system also does this at a normal restart or shutdown.</p>"
		  "<form method=\"post\" action=\"/action\">");
	bprintf(&b, "<input type=\"hidden\" name=\"csrf\" value=\"%s\">", sess->csrf);
	bputs(&b, "<input type=\"hidden\" name=\"action\" value=\"save\">"
		  "<button type=\"submit\">Save all changes now</button></form></div>");

	/* 3. password */
	bputs(&b, "<div class=\"card\"><h2>3. Change the admin password</h2>"
		  "<p class=\"muted\">Use at least 6 characters. Do not use the characters &quot; \\ $ ` or a line break. The new password works for admin login, sudo and new ISOs.</p>"
		  "<form method=\"post\" action=\"/action\">");
	bprintf(&b, "<input type=\"hidden\" name=\"csrf\" value=\"%s\">", sess->csrf);
	bputs(&b, "<input type=\"hidden\" name=\"action\" value=\"password\">"
		  "<label for=\"p1\">New password</label>"
		  "<input id=\"p1\" type=\"password\" name=\"p1\" autocomplete=\"new-password\" required>"
		  "<label for=\"p2\">New password again</label>"
		  "<input id=\"p2\" type=\"password\" name=\"p2\" autocomplete=\"new-password\" required>"
		  "<button type=\"submit\">Change admin password</button></form></div>");

	/* 4. create ISO */
	bputs(&b, "<div class=\"card\"><h2>4. Create a new ISO with these settings</h2>"
		  "<p class=\"muted\">Makes a new ISO with the current startup website and admin password. It takes 10 to 20 minutes and needs about 4 GB free on the USB stick. Use an 8 GB or larger stick. Chrome bookmarks and saved passwords are not in the ISO.</p>"
		  "<form method=\"post\" action=\"/action\">");
	bprintf(&b, "<input type=\"hidden\" name=\"csrf\" value=\"%s\">", sess->csrf);
	bputs(&b, "<input type=\"hidden\" name=\"action\" value=\"build-iso\">"
		  "<label for=\"outdir\">Folder for the new ISO</label>"
		  "<input id=\"outdir\" type=\"text\" name=\"outdir\" placeholder=\"/mnt/share\" required>"
		  "<p class=\"muted\">A mounted network drive, an external USB drive, or a folder on the stick. The file is named chromekiosk-amd64.iso.</p>"
		  "<label class=\"check\"><input type=\"checkbox\" name=\"overwrite\" value=\"1\">Overwrite the file if it already exists</label>"
		  "<button type=\"submit\">Create new ISO</button></form></div>");

	/* 5. write USB */
	bputs(&b, "<div class=\"card\"><h2>5. Write an ISO file to a USB stick</h2>"
		  "<p class=\"muted\">This erases one whole USB stick. It cannot write to the stick the iMac is running from.</p>");
	bputs(&b, "<pre>");
	bescape(&b, usb.s ? usb.s : "");
	bputs(&b, "</pre><form method=\"post\" action=\"/action\">");
	bprintf(&b, "<input type=\"hidden\" name=\"csrf\" value=\"%s\">", sess->csrf);
	bputs(&b, "<input type=\"hidden\" name=\"action\" value=\"write-usb\">"
		  "<label for=\"iso\">ISO file path</label>"
		  "<input id=\"iso\" type=\"text\" name=\"iso\" placeholder=\"/home/kiosk/chromekiosk-amd64.iso\" required>"
		  "<label for=\"dev\">USB disk to erase (for example /dev/sdb)</label>"
		  "<input id=\"dev\" type=\"text\" name=\"dev\" placeholder=\"/dev/sdb\" required>"
		  "<label for=\"confirm\">Type ERASE to confirm</label>"
		  "<input id=\"confirm\" type=\"text\" name=\"confirm\" placeholder=\"ERASE\" autocomplete=\"off\" required>"
		  "<button class=\"danger\" type=\"submit\">Write ISO to USB stick</button></form></div>");

	/* 6. status */
	bputs(&b, "<div class=\"card\"><h2>6. Status and storage</h2>"
		  "<p class=\"muted\">Show the hostname, USB storage, and free space.</p>"
		  "<p><a href=\"/status\">Open status page</a></p></div>");

	page_foot(&b);
	send_html(fd, 200, NULL, &b);
	bfree(&b);
	bfree(&usb);
}

static void render_job(int fd)
{
	buf b;
	binit(&b);
	int code = job_exit_code();
	int running = job_running();

	char log[20001];
	size_t n = 0;
	if (read_whole(RUN_DIR "/job.log", log, sizeof log, &n) != 0)
		n = 0;

	page_head_refresh(&b, "Chrome Kiosk dashboard - job", running);
	bprintf(&b, "<h1>%s</h1><p class=\"sub\">%s</p>",
		running ? "Working..." : (code == 0 ? "Finished" : "Finished with an error"),
		running ? "This page refreshes every 2 seconds." : "");
	if (!running) {
		if (code == 0)
			bputs(&b, "<div class=\"ok\">The job finished.</div>");
		else
			bprintf(&b, "<div class=\"err\">The job failed (status %d). Read the message below.</div>", code < 0 ? -1 : code);
	}
	bputs(&b, "<div class=\"card\"><h2>Message</h2><pre>");
	bescape(&b, log);
	if (!n)
		bputs(&b, running ? "Starting..." : "(no message)");
	bputs(&b, "</pre><p><a href=\"/\">Back to the dashboard</a></p></div>");
	page_foot(&b);
	send_html(fd, 200, NULL, &b);
	bfree(&b);
}

static void render_status(int fd)
{
	buf b, out;
	binit(&b);
	binit(&out);
	char *argv[] = { (char *)ACTION_BIN, (char *)"status", NULL };
	run_output(argv, &out);
	page_head(&b, "Chrome Kiosk dashboard - status");
	bputs(&b, "<h1>Status and storage</h1><p class=\"sub\">This page listens on 127.0.0.1:8080 only.</p>"
		  "<div class=\"card\"><pre>");
	bescape(&b, out.s ? out.s : "");
	bputs(&b, "</pre><p><a href=\"/\">Back to the dashboard</a></p></div>");
	page_foot(&b);
	send_html(fd, 200, NULL, &b);
	bfree(&b);
	bfree(&out);
}

static void render_message(int fd, int code, const char *title, const char *msg, int logged_in)
{
	buf b;
	binit(&b);
	page_head(&b, title);
	bprintf(&b, "<h1>%s</h1>", title);
	bprintf(&b, "<div class=\"err\">%s</div>", msg);
	if (logged_in)
		bputs(&b, "<p><a href=\"/\">Back to the dashboard</a></p>");
	else
		bputs(&b, "<p><a href=\"/login\">Log in</a></p>");
	page_foot(&b);
	send_html(fd, code, NULL, &b);
	bfree(&b);
}

/* ---------- request handling ---------- */

static void handle_client(int fd)
{
	char req[MAX_REQ + 1];
	size_t have = 0;
	char *hdr_end = NULL;

	while (have < MAX_REQ) {
		ssize_t r = recv(fd, req + have, MAX_REQ - have, 0);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		if (r == 0)
			break;
		have += (size_t)r;
		req[have] = '\0';
		hdr_end = strstr(req, "\r\n\r\n");
		if (hdr_end)
			break;
	}
	if (!hdr_end)
		return;
	size_t hdr_len = (size_t)(hdr_end - req) + 4;

	char method[16] = { 0 }, target[512] = { 0 };
	if (sscanf(req, "%15s %511s", method, target) != 2) {
		send_resp(fd, 400, "text/plain; charset=utf-8", NULL, "Bad request\n", 12);
		return;
	}
	char *q = strchr(target, '?');
	if (q)
		*q = '\0';

	char cookie[1024] = { 0 };
	size_t clen = 0;
	{
		/* Parse headers line by line. */
		char *p = strstr(req, "\r\n");
		if (p)
			p += 2;
		while (p && p < hdr_end) {
			char *nl = strstr(p, "\r\n");
			if (!nl || nl > hdr_end)
				break;
			if (strncasecmp(p, "Content-Length:", 15) == 0) {
				long v = strtol(p + 15, NULL, 10);
				if (v > 0)
					clen = (size_t)v;
			} else if (strncasecmp(p, "Cookie:", 7) == 0) {
				char *v = p + 7;
				while (*v == ' ' || *v == '\t')
					v++;
				size_t vn = (size_t)(nl - v);
				if (vn >= sizeof cookie)
					vn = sizeof cookie - 1;
				memcpy(cookie, v, vn);
				cookie[vn] = '\0';
			}
			p = nl + 2;
		}
	}
	if (clen > 8000) {
		send_resp(fd, 413, "text/plain; charset=utf-8", NULL, "Too large\n", 10);
		return;
	}
	while (have < hdr_len + clen && have < MAX_REQ) {
		ssize_t r = recv(fd, req + have, MAX_REQ - have, 0);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		if (r == 0)
			break;
		have += (size_t)r;
	}
	if (have < hdr_len + clen) {
		send_resp(fd, 400, "text/plain; charset=utf-8", NULL, "Incomplete request\n", 19);
		return;
	}
	char *body = req + hdr_len;
	body[clen] = '\0';

	field_t fields[24];
	int nf = 0;
	if (strcmp(method, "POST") == 0)
		nf = parse_form(body, clen, fields, 24);

	session_t *sess = session_get(cookie);
	int is_get = strcmp(method, "GET") == 0;
	int is_post = strcmp(method, "POST") == 0;

	if (strcmp(target, "/favicon.ico") == 0) {
		send_resp(fd, 204, "text/plain", NULL, "", 0);
		return;
	}

	if (is_get && strcmp(target, "/login") == 0) {
		if (sess)
			redirect_to(fd, "/", NULL);
		else
			render_login(fd, NULL);
		return;
	}

	if (is_post && strcmp(target, "/login") == 0) {
		const char *pw = field_get(fields, nf, "password");
		if (pw && check_password(pw)) {
			session_t *ns = session_new();
			if (!ns) {
				render_login(fd, "Too many sessions. Try again.");
				return;
			}
			char extra[256];
			snprintf(extra, sizeof extra,
				 "Set-Cookie: kiosk_session=%s; HttpOnly; SameSite=Strict; Path=/; Max-Age=%d\r\n",
				 ns->token, SESSION_TTL);
			redirect_to(fd, "/", extra);
		} else {
			sleep_ms(1200);
			const char *msg = "Wrong password. Try again.";
			buf b;
			binit(&b);
			page_head(&b, "Chrome Kiosk dashboard - login");
			bputs(&b, "<h1>Chrome Kiosk dashboard</h1>"
				  "<p class=\"sub\">This page works only on this computer (127.0.0.1:8080).</p>");
			bprintf(&b, "<div class=\"err\">%s</div>", msg);
			bputs(&b, "<div class=\"card\"><h2>Admin login</h2>"
				  "<p class=\"muted\">Type the admin password to see the controls.</p>"
				  "<form method=\"post\" action=\"/login\">"
				  "<label for=\"pw\">Admin password</label>"
				  "<input id=\"pw\" type=\"password\" name=\"password\" autocomplete=\"current-password\" autofocus required>"
				  "<button type=\"submit\">Log in</button></form></div>");
			page_foot(&b);
			send_html(fd, 401, NULL, &b);
			bfree(&b);
		}
		return;
	}

	if (is_post && strcmp(target, "/logout") == 0) {
		session_drop(cookie);
		redirect_to(fd, "/login",
			    "Set-Cookie: kiosk_session=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0\r\n");
		return;
	}

	/* Everything below needs a logged-in admin. */
	if (!sess) {
		if (is_get)
			redirect_to(fd, "/login", NULL);
		else
			send_resp(fd, 401, "text/plain; charset=utf-8", NULL, "Login required\n", 15);
		return;
	}

	if (is_get && (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0)) {
		render_dashboard(fd, sess);
		return;
	}
	if (is_get && strcmp(target, "/job") == 0) {
		render_job(fd);
		return;
	}
	if (is_get && strcmp(target, "/status") == 0) {
		render_status(fd);
		return;
	}
	if (is_post && strcmp(target, "/action") == 0) {
		const char *csrf = field_get(fields, nf, "csrf");
		if (!csrf || strcmp(csrf, sess->csrf) != 0) {
			render_message(fd, 403, "Request refused",
				       "The form was not valid. Go back to the dashboard and try again.", 1);
			return;
		}
		const char *act = field_get(fields, nf, "action");
		if (!act) {
			render_message(fd, 400, "Bad request", "No action given.", 1);
			return;
		}
		if (job_running()) {
			redirect_to(fd, "/job", NULL);
			return;
		}
		if (strcmp(act, "set-url") == 0) {
			const char *url = field_get(fields, nf, "url");
			const char *restart = field_get(fields, nf, "restart");
			if (!url || strlen(url) > 2000 || strchr(url, '\n') || strchr(url, '\r')) {
				render_message(fd, 400, "Bad request", "The website address is not valid.", 1);
				return;
			}
			char *argv[4] = { (char *)"set-url", (char *)url, NULL, NULL };
			int n = 2;
			if (restart && strcmp(restart, "1") == 0)
				argv[n++] = (char *)"restart";
			if (spawn_job(argv, n, NULL, NULL) != 0) {
				render_message(fd, 500, "Error", "Could not start the job.", 1);
				return;
			}
			redirect_to(fd, "/job", NULL);
			return;
		}
		if (strcmp(act, "save") == 0) {
			char *argv[] = { (char *)"save" };
			if (spawn_job(argv, 1, NULL, NULL) != 0) {
				render_message(fd, 500, "Error", "Could not start the job.", 1);
				return;
			}
			redirect_to(fd, "/job", NULL);
			return;
		}
		if (strcmp(act, "password") == 0) {
			const char *p1 = field_get(fields, nf, "p1");
			const char *p2 = field_get(fields, nf, "p2");
			if (!p1 || !p2 || strlen(p1) > 200 || strlen(p2) > 200) {
				render_message(fd, 400, "Bad request", "The password is not valid.", 1);
				return;
			}
			char *argv[] = { (char *)"password" };
			if (spawn_job(argv, 1, p1, p2) != 0) {
				render_message(fd, 500, "Error", "Could not start the job.", 1);
				return;
			}
			redirect_to(fd, "/job", NULL);
			return;
		}
		if (strcmp(act, "build-iso") == 0) {
			const char *outdir = field_get(fields, nf, "outdir");
			const char *ov = field_get(fields, nf, "overwrite");
			if (!outdir || !outdir[0] || strlen(outdir) > 1000 ||
			    strchr(outdir, '\n') || strchr(outdir, '\r')) {
				render_message(fd, 400, "Bad request", "The folder is not valid.", 1);
				return;
			}
			char *argv[] = { (char *)"build-iso", (char *)outdir,
					 (char *)(ov && strcmp(ov, "1") == 0 ? "1" : "0") };
			if (spawn_job(argv, 3, NULL, NULL) != 0) {
				render_message(fd, 500, "Error", "Could not start the job.", 1);
				return;
			}
			redirect_to(fd, "/job", NULL);
			return;
		}
		if (strcmp(act, "write-usb") == 0) {
			const char *iso = field_get(fields, nf, "iso");
			const char *dev = field_get(fields, nf, "dev");
			const char *confirm = field_get(fields, nf, "confirm");
			if (!iso || !iso[0] || strlen(iso) > 1000 || strchr(iso, '\n') ||
			    !dev || !dev[0] || strlen(dev) > 100 || strchr(dev, '\n')) {
				render_message(fd, 400, "Bad request", "The ISO path or the disk is not valid.", 1);
				return;
			}
			if (!confirm || strcmp(confirm, "ERASE") != 0) {
				render_message(fd, 400, "Not confirmed",
					       "Type ERASE in the confirmation box to erase the USB stick.", 1);
				return;
			}
			char *argv[] = { (char *)"write-usb", (char *)iso, (char *)dev };
			if (spawn_job(argv, 3, NULL, NULL) != 0) {
				render_message(fd, 500, "Error", "Could not start the job.", 1);
				return;
			}
			redirect_to(fd, "/job", NULL);
			return;
		}
		render_message(fd, 400, "Bad request", "Unknown action.", 1);
		return;
	}

	render_message(fd, 404, "Not found", "That page does not exist.", sess != NULL);
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	mkdir(RUN_DIR, 0700);
	chmod(RUN_DIR, 0700);
	umask(077);

	int srv = socket(AF_INET, SOCK_STREAM, 0);
	if (srv < 0) {
		perror("socket");
		return 1;
	}
	int on = 1;
	setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons(PORT);
	if (inet_pton(AF_INET, BIND_ADDR, &addr.sin_addr) != 1) {
		fprintf(stderr, "Bad bind address\n");
		return 1;
	}
	if (bind(srv, (struct sockaddr *)&addr, sizeof addr) != 0) {
		perror("bind 127.0.0.1:8080");
		return 1;
	}
	if (listen(srv, 16) != 0) {
		perror("listen");
		return 1;
	}
	fprintf(stderr, "kiosk-web listening on http://%s:%d/\n", BIND_ADDR, PORT);

	for (;;) {
		int fd = accept(srv, NULL, NULL);
		if (fd < 0) {
			if (errno == EINTR)
				continue;
			sleep_ms(100);
			continue;
		}
		struct timeval tv;
		tv.tv_sec = 5;
		tv.tv_usec = 0;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
		handle_client(fd);
		shutdown(fd, SHUT_WR);
		close(fd);
		/* Reap finished job children. */
		int st;
		while (waitpid(-1, &st, WNOHANG) > 0)
			;
	}
	return 0;
}

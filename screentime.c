#define _GNU_SOURCE
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "config.h"
#include "ext-idle-notify-v1-client-protocol.h"

#define MAXMONS 16
#define MAXLINE 4096
#define MAXNAME 128
#define MAXTITLE 512
#define DAYLEN 16

struct monitor {
	char name[MAXNAME];
	char app[MAXNAME];
	char title[MAXTITLE];
};

struct tracker {
	sqlite3 *db;
	sqlite3_stmt *upsert;
	struct monitor mons[MAXMONS];
	size_t nmons;
	int selmon;
	int idle;
	int tracking;
	int64_t start_mono;
	char day[DAYLEN];
	char app[MAXNAME];
	char title[MAXTITLE];
	struct wl_display *dpy;
	struct wl_registry *reg;
	struct wl_seat *seat;
	struct ext_idle_notifier_v1 *notifier;
	struct ext_idle_notification_v1 *notif;
	int wl_fd;
};

struct report_opts {
	const char *app;
	const char *day;
	const char *dbpath;
	int limit;
	int titles;
	int week;
};

static void on_idled(void *data, struct ext_idle_notification_v1 *notif);
static void on_resumed(void *data, struct ext_idle_notification_v1 *notif);
static void on_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version);
static void on_global_remove(void *data, struct wl_registry *reg, uint32_t name);

static volatile sig_atomic_t stopping;

static const char *const browserapps[] = BROWSERAPPS;

static const struct ext_idle_notification_v1_listener idle_listener = {
	.idled = on_idled,
	.resumed = on_resumed
};

static const struct wl_registry_listener reg_listener = {
	.global = on_global,
	.global_remove = on_global_remove
};

static void
on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static int64_t
mono_secs(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		return 0;
	return (int64_t)ts.tv_sec;
}

static void
day_from_time(time_t t, char *out, size_t sz)
{
	struct tm tm;

	localtime_r(&t, &tm);
	strftime(out, sz, "%Y-%m-%d", &tm);
}

static void
copy_str(char *dst, size_t sz, const char *src)
{
	size_t n;

	if (sz == 0)
		return;
	n = strlen(src);
	if (n >= sz)
		n = sz - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static void
trim_inplace(char *s)
{
	size_t len;
	char *p;

	len = strlen(s);
	while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
	    s[len - 1] == ' ' || s[len - 1] == '\t'))
		s[--len] = '\0';
	for (p = s; *p == ' ' || *p == '\t'; p++)
		continue;
	if (p != s)
		memmove(s, p, strlen(p) + 1);
}

static int
browser_app(const char *app)
{
	size_t i, n;

	n = sizeof(browserapps) / sizeof(browserapps[0]);
	for (i = 0; i < n; i++) {
		if (strcasestr(app, browserapps[i]))
			return 1;
	}
	return 0;
}

static void
strip_browser_suffix(char *title)
{
	static const char *const suffixes[] = {
		" - Brave",
		" - Chromium",
		" - Google Chrome",
		" - Mozilla Firefox",
		" - LibreWolf"
	};
	size_t i, n, tlen, slen;

	tlen = strlen(title);
	n = sizeof(suffixes) / sizeof(suffixes[0]);
	for (i = 0; i < n; i++) {
		slen = strlen(suffixes[i]);
		if (tlen > slen && strcmp(title + tlen - slen, suffixes[i]) == 0) {
			title[tlen - slen] = '\0';
			return;
		}
	}
}

static int
mkdir_parents(const char *path)
{
	char tmp[PATH_MAX];
	char *p;

	if (strlen(path) >= sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	copy_str(tmp, sizeof(tmp), path);
	for (p = tmp + 1; *p != '\0'; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
			return -1;
		*p = '/';
	}
	return 0;
}

static int
default_db_path(char *out, size_t sz)
{
	const char *xdg;
	const char *home;
	int n;

	xdg = getenv("XDG_DATA_HOME");
	if (xdg && xdg[0] != '\0') {
		n = snprintf(out, sz, "%s/%s", xdg, DBRELPATH);
	} else {
		home = getenv("HOME");
		if (!home || home[0] == '\0')
			return -1;
		n = snprintf(out, sz, "%s/.local/share/%s", home, DBRELPATH);
	}
	if (n < 0 || (size_t)n >= sz)
		return -1;
	return 0;
}

static int
open_db(const char *path, sqlite3 **out)
{
	const char *schema = "PRAGMA journal_mode=WAL; PRAGMA busy_timeout=5000; CREATE TABLE IF NOT EXISTS usage (day TEXT NOT NULL, app TEXT NOT NULL, title TEXT NOT NULL, seconds INTEGER NOT NULL, PRIMARY KEY (day, app, title));";
	sqlite3 *db = NULL;
	char *errmsg = NULL;

	if (mkdir_parents(path) < 0) {
		warn("%s", path);
		return -1;
	}
	if (sqlite3_open(path, &db) != SQLITE_OK) {
		warnx("sqlite: %s", db ? sqlite3_errmsg(db) : "out of memory");
		if (db)
			sqlite3_close(db);
		return -1;
	}
	if (sqlite3_exec(db, schema, NULL, NULL, &errmsg) != SQLITE_OK) {
		warnx("sqlite: %s", errmsg ? errmsg : sqlite3_errmsg(db));
		sqlite3_free(errmsg);
		sqlite3_close(db);
		return -1;
	}
	*out = db;
	return 0;
}

static int
prepare_upsert(sqlite3 *db, sqlite3_stmt **out)
{
	const char *sql = "INSERT INTO usage (day, app, title, seconds) VALUES (?1, ?2, ?3, ?4) ON CONFLICT (day, app, title) DO UPDATE SET seconds = seconds + excluded.seconds;";

	if (sqlite3_prepare_v2(db, sql, -1, out, NULL) != SQLITE_OK) {
		warnx("sqlite prepare: %s", sqlite3_errmsg(db));
		return -1;
	}
	return 0;
}

static void
flush_active(struct tracker *tr)
{
	int64_t now, delta;
	char today[DAYLEN];

	if (!tr->tracking || tr->idle || tr->app[0] == '\0')
		return;
	now = mono_secs();
	delta = now - tr->start_mono;
	tr->start_mono = now;
	if (delta > 0) {
		sqlite3_reset(tr->upsert);
		sqlite3_clear_bindings(tr->upsert);
		sqlite3_bind_text(tr->upsert, 1, tr->day, -1, SQLITE_STATIC);
		sqlite3_bind_text(tr->upsert, 2, tr->app, -1, SQLITE_STATIC);
		sqlite3_bind_text(tr->upsert, 3, tr->title, -1, SQLITE_STATIC);
		sqlite3_bind_int64(tr->upsert, 4, delta);
		if (sqlite3_step(tr->upsert) != SQLITE_DONE)
			warnx("sqlite step: %s", sqlite3_errmsg(tr->db));
	}
	day_from_time(time(NULL), today, sizeof(today));
	if (strcmp(tr->day, today) != 0)
		copy_str(tr->day, sizeof(tr->day), today);
}

static void
set_active(struct tracker *tr, const char *app, const char *title)
{
	char cleaned[MAXTITLE];

	copy_str(cleaned, sizeof(cleaned), title);
	trim_inplace(cleaned);
	if (browser_app(app))
		strip_browser_suffix(cleaned);
	if (tr->tracking && strcmp(tr->app, app) == 0 &&
	    strcmp(tr->title, cleaned) == 0)
		return;
	flush_active(tr);
	copy_str(tr->app, sizeof(tr->app), app);
	copy_str(tr->title, sizeof(tr->title), cleaned);
	day_from_time(time(NULL), tr->day, sizeof(tr->day));
	tr->start_mono = mono_secs();
	tr->tracking = tr->app[0] != '\0';
}

static struct monitor *
find_monitor(struct tracker *tr, const char *name)
{
	size_t i;
	struct monitor *mp;

	for (i = 0; i < tr->nmons; i++) {
		mp = &tr->mons[i];
		if (strcmp(mp->name, name) == 0)
			return mp;
	}
	if (tr->nmons >= MAXMONS)
		return NULL;
	mp = &tr->mons[tr->nmons++];
	memset(mp, 0, sizeof(*mp));
	copy_str(mp->name, sizeof(mp->name), name);
	return mp;
}

static void
handle_dwl_line(struct tracker *tr, char *line)
{
	char *sp1;
	char *sp2;
	char *key;
	char *val;
	struct monitor *mp;
	int idx;

	trim_inplace(line);
	if (line[0] == '\0')
		return;
	sp1 = strchr(line, ' ');
	if (!sp1)
		return;
	*sp1 = '\0';
	key = sp1 + 1;
	sp2 = strchr(key, ' ');
	if (sp2) {
		*sp2 = '\0';
		val = sp2 + 1;
	} else {
		val = "";
	}
	mp = find_monitor(tr, line);
	if (!mp)
		return;
	idx = (int)(mp - tr->mons);
	if (strcmp(key, "appid") == 0) {
		copy_str(mp->app, sizeof(mp->app), val);
		trim_inplace(mp->app);
		if (idx == tr->selmon)
			set_active(tr, mp->app, mp->title);
	} else if (strcmp(key, "title") == 0) {
		copy_str(mp->title, sizeof(mp->title), val);
		trim_inplace(mp->title);
		if (idx == tr->selmon)
			set_active(tr, mp->app, mp->title);
	} else if (strcmp(key, "selmon") == 0 && strcmp(val, "1") == 0) {
		tr->selmon = idx;
		set_active(tr, mp->app, mp->title);
	}
}

static void
on_idled(void *data, struct ext_idle_notification_v1 *notif)
{
	struct tracker *tr = data;

	(void)notif;
	flush_active(tr);
	tr->idle = 1;
}

static void
on_resumed(void *data, struct ext_idle_notification_v1 *notif)
{
	struct tracker *tr = data;

	(void)notif;
	tr->idle = 0;
	day_from_time(time(NULL), tr->day, sizeof(tr->day));
	tr->start_mono = mono_secs();
}

static void
bind_idle_notif(struct tracker *tr)
{
	if (tr->notif || !tr->notifier || !tr->seat)
		return;
	tr->notif = ext_idle_notifier_v1_get_idle_notification(
	    tr->notifier, IDLETIMEOUTMS, tr->seat);
	if (!tr->notif) {
		warnx("failed to create idle notification");
		return;
	}
	ext_idle_notification_v1_add_listener(tr->notif, &idle_listener, tr);
}

static void
on_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
	struct tracker *tr = data;

	(void)version;
	if (strcmp(iface, wl_seat_interface.name) == 0 && !tr->seat) {
		tr->seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
		bind_idle_notif(tr);
	} else if (strcmp(iface, ext_idle_notifier_v1_interface.name) == 0 &&
	    !tr->notifier) {
		tr->notifier = wl_registry_bind(reg, name,
		    &ext_idle_notifier_v1_interface, 1);
		bind_idle_notif(tr);
	}
}

static void
on_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static void
init_wayland(struct tracker *tr)
{
	tr->wl_fd = -1;
	tr->dpy = wl_display_connect(NULL);
	if (!tr->dpy) {
		warnx("wayland unavailable, idle pause disabled");
		return;
	}
	tr->reg = wl_display_get_registry(tr->dpy);
	if (!tr->reg) {
		wl_display_disconnect(tr->dpy);
		tr->dpy = NULL;
		return;
	}
	wl_registry_add_listener(tr->reg, &reg_listener, tr);
	wl_display_roundtrip(tr->dpy);
	if (!tr->notif) {
		warnx("ext-idle-notify-v1 unavailable, idle pause disabled");
		return;
	}
	tr->wl_fd = wl_display_get_fd(tr->dpy);
}

static void
cleanup_wayland(struct tracker *tr)
{
	if (tr->notif)
		ext_idle_notification_v1_destroy(tr->notif);
	if (tr->notifier)
		ext_idle_notifier_v1_destroy(tr->notifier);
	if (tr->seat)
		wl_seat_destroy(tr->seat);
	if (tr->reg)
		wl_registry_destroy(tr->reg);
	if (tr->dpy)
		wl_display_disconnect(tr->dpy);
}

static int
drain_stdin(struct tracker *tr, char *buf, size_t *len, int *drop)
{
	ssize_t n;
	char *nl;
	size_t line_len;

	n = read(STDIN_FILENO, buf + *len, MAXLINE - 1 - *len);
	if (n == 0)
		return 0;
	if (n < 0) {
		if (errno == EINTR || errno == EAGAIN)
			return 1;
		return -1;
	}
	*len += (size_t)n;
	buf[*len] = '\0';
	while ((nl = strchr(buf, '\n'))) {
		*nl = '\0';
		if (*drop)
			*drop = 0;
		else
			handle_dwl_line(tr, buf);
		line_len = (size_t)(nl - buf) + 1;
		*len -= line_len;
		memmove(buf, nl + 1, *len + 1);
	}
	if (*len >= MAXLINE - 1) {
		*len = 0;
		*drop = 1;
	}
	return 1;
}

static void
daemon_loop(struct tracker *tr)
{
	struct pollfd fds[2];
	char buf[MAXLINE];
	size_t len = 0;
	int drop = 0;
	int nfds, rc;

	while (!stopping) {
		nfds = 1;
		fds[0].fd = STDIN_FILENO;
		fds[0].events = POLLIN;
		fds[0].revents = 0;
		if (tr->wl_fd >= 0 && wl_display_flush(tr->dpy) < 0 && errno != EAGAIN) {
			warnx("wayland disconnected");
			tr->wl_fd = -1;
		}
		if (tr->wl_fd >= 0) {
			fds[1].fd = tr->wl_fd;
			fds[1].events = POLLIN;
			fds[1].revents = 0;
			nfds = 2;
		}
		rc = poll(fds, (nfds_t)nfds, FLUSHSECS * 1000);
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc < 0)
			break;
		if (rc == 0) {
			flush_active(tr);
			continue;
		}
		if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) &&
		    drain_stdin(tr, buf, &len, &drop) <= 0)
			break;
		if (nfds == 2 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) &&
		    (!(fds[1].revents & POLLIN) || wl_display_dispatch(tr->dpy) < 0)) {
			warnx("wayland disconnected");
			tr->wl_fd = -1;
		}
	}
}

static int
run_daemon(const char *dbpath)
{
	struct tracker tr;
	struct sigaction sa;
	int ret = -1;

	memset(&tr, 0, sizeof(tr));
	tr.selmon = -1;
	tr.wl_fd = -1;
	if (open_db(dbpath, &tr.db) < 0)
		return -1;
	if (prepare_upsert(tr.db, &tr.upsert) < 0)
		goto close_db;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	init_wayland(&tr);
	daemon_loop(&tr);
	flush_active(&tr);
	ret = 0;
	cleanup_wayland(&tr);
	sqlite3_finalize(tr.upsert);
close_db:
	sqlite3_close(tr.db);
	return ret;
}

static void
format_duration(char *out, size_t sz, int64_t secs)
{
	int64_t mins, hrs;

	if (secs <= 0) {
		snprintf(out, sz, "0 min");
		return;
	}
	if (secs < 60) {
		snprintf(out, sz, "<1 min");
		return;
	}
	mins = secs / 60;
	hrs = mins / 60;
	mins = mins % 60;
	if (hrs == 0)
		snprintf(out, sz, "%lld min", (long long)mins);
	else if (mins == 0)
		snprintf(out, sz, "%lld hr", (long long)hrs);
	else
		snprintf(out, sz, "%lld hr, %lld min",
		    (long long)hrs, (long long)mins);
}

static void
truncate_utf8(char *s, size_t max)
{
	size_t len;

	len = strlen(s);
	if (len <= max)
		return;
	while (max > 0 && ((unsigned char)s[max] & 0xc0) == 0x80)
		max--;
	s[max] = '\0';
}

static int
parse_day(const char *s, struct tm *out)
{
	char *end;
	long y, m, d;
	size_t i;

	if (strlen(s) != 10 || s[4] != '-' || s[7] != '-')
		return -1;
	for (i = 0; i < 10; i++) {
		if (i == 4 || i == 7)
			continue;
		if (s[i] < '0' || s[i] > '9')
			return -1;
	}
	errno = 0;
	y = strtol(s, &end, 10);
	if (errno || end != s + 4 || y < 1970 || y > 9999)
		return -1;
	m = strtol(s + 5, &end, 10);
	if (errno || end != s + 7 || m < 1 || m > 12)
		return -1;
	d = strtol(s + 8, &end, 10);
	if (errno || end != s + 10 || d < 1 || d > 31)
		return -1;
	memset(out, 0, sizeof(*out));
	out->tm_year = (int)(y - 1900);
	out->tm_mon = (int)(m - 1);
	out->tm_mday = (int)d;
	out->tm_hour = 12;
	out->tm_isdst = -1;
	if (mktime(out) == (time_t)-1)
		return -1;
	if (out->tm_year != (int)(y - 1900) ||
	    out->tm_mon != (int)(m - 1) ||
	    out->tm_mday != (int)d)
		return -1;
	return 0;
}

static int64_t
query_sum_range(sqlite3 *db, const char *start, const char *end)
{
	const char *sql = "SELECT COALESCE(SUM(seconds), 0) FROM usage WHERE day >= ?1 AND day <= ?2;";
	sqlite3_stmt *st;
	int64_t total = 0;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return 0;
	sqlite3_bind_text(st, 1, start, -1, SQLITE_STATIC);
	sqlite3_bind_text(st, 2, end, -1, SQLITE_STATIC);
	if (sqlite3_step(st) == SQLITE_ROW)
		total = sqlite3_column_int64(st, 0);
	sqlite3_finalize(st);
	return total;
}

static void
print_bar_row(const char *label, int64_t secs, int64_t max_secs)
{
	char dur[32];
	int j, fill = 0;

	if (max_secs > 0 && secs > 0) {
		fill = (int)(((double)secs / (double)max_secs) * CHARTWIDTH);
		if (fill == 0)
			fill = 1;
	}
	format_duration(dur, sizeof(dur), secs);
	printf("  %s  ", label);
	for (j = 0; j < CHARTWIDTH; j++)
		fputs(j < fill ? "█" : "░", stdout);
	printf("  %s\n", dur);
}

static void
print_week_chart(sqlite3 *db, const struct tm *end_tm)
{
	struct tm cur;
	char days[7][DAYLEN];
	char labels[7][8];
	int64_t totals[7];
	int64_t max_secs = 0;
	int i;

	for (i = 0; i < 7; i++) {
		cur = *end_tm;
		cur.tm_mday -= (6 - i);
		mktime(&cur);
		strftime(days[i], sizeof(days[i]), "%Y-%m-%d", &cur);
		strftime(labels[i], sizeof(labels[i]), "%a", &cur);
		totals[i] = query_sum_range(db, days[i], days[i]);
		if (totals[i] > max_secs)
			max_secs = totals[i];
	}
	for (i = 0; i < 7; i++)
		print_bar_row(labels[i], totals[i], max_secs);
	putchar('\n');
}

static void
print_titles(sqlite3 *db, const char *start, const char *end, const char *app, int limit, int indent)
{
	const char *sql = "SELECT title, SUM(seconds) FROM usage WHERE day >= ?1 AND day <= ?2 AND app = ?3 GROUP BY title ORDER BY SUM(seconds) DESC LIMIT ?4;";
	sqlite3_stmt *st;
	const unsigned char *txt;
	char name[MAXTITLE];
	char dur[32];
	int64_t secs;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return;
	sqlite3_bind_text(st, 1, start, -1, SQLITE_STATIC);
	sqlite3_bind_text(st, 2, end, -1, SQLITE_STATIC);
	sqlite3_bind_text(st, 3, app, -1, SQLITE_STATIC);
	sqlite3_bind_int(st, 4, limit);
	while (sqlite3_step(st) == SQLITE_ROW) {
		txt = sqlite3_column_text(st, 0);
		secs = sqlite3_column_int64(st, 1);
		copy_str(name, sizeof(name), txt ? (const char *)txt : "");
		if (name[0] == '\0')
			copy_str(name, sizeof(name), "(untitled)");
		truncate_utf8(name, 48);
		format_duration(dur, sizeof(dur), secs);
		printf("%*s%-50s %s\n", indent, "", name, dur);
	}
	sqlite3_finalize(st);
}

static void
print_app_filter(sqlite3 *db, const char *start, const char *end, const char *pattern, int limit)
{
	const char *sql = "SELECT title, SUM(seconds) FROM usage WHERE day >= ?1 AND day <= ?2 AND lower(app) LIKE '%' || lower(?3) || '%' GROUP BY title ORDER BY SUM(seconds) DESC LIMIT ?4;";
	const char *sum_sql = "SELECT COALESCE(SUM(seconds), 0) FROM usage WHERE day >= ?1 AND day <= ?2 AND lower(app) LIKE '%' || lower(?3) || '%';";
	sqlite3_stmt *st;
	const unsigned char *txt;
	char name[MAXTITLE];
	char dur[32];
	int64_t total = 0, secs;

	if (sqlite3_prepare_v2(db, sum_sql, -1, &st, NULL) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, start, -1, SQLITE_STATIC);
		sqlite3_bind_text(st, 2, end, -1, SQLITE_STATIC);
		sqlite3_bind_text(st, 3, pattern, -1, SQLITE_STATIC);
		if (sqlite3_step(st) == SQLITE_ROW)
			total = sqlite3_column_int64(st, 0);
		sqlite3_finalize(st);
	}
	format_duration(dur, sizeof(dur), total);
	printf("%s  %s\n\n", pattern, dur);
	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return;
	sqlite3_bind_text(st, 1, start, -1, SQLITE_STATIC);
	sqlite3_bind_text(st, 2, end, -1, SQLITE_STATIC);
	sqlite3_bind_text(st, 3, pattern, -1, SQLITE_STATIC);
	sqlite3_bind_int(st, 4, limit);
	while (sqlite3_step(st) == SQLITE_ROW) {
		txt = sqlite3_column_text(st, 0);
		secs = sqlite3_column_int64(st, 1);
		copy_str(name, sizeof(name), txt ? (const char *)txt : "");
		if (name[0] == '\0')
			copy_str(name, sizeof(name), "(untitled)");
		truncate_utf8(name, 50);
		format_duration(dur, sizeof(dur), secs);
		printf("  %-50s %s\n", name, dur);
	}
	sqlite3_finalize(st);
}

static void
print_apps(sqlite3 *db, const char *start, const char *end, int limit, int show_titles)
{
	const char *sql = "SELECT app, SUM(seconds) FROM usage WHERE day >= ?1 AND day <= ?2 GROUP BY app ORDER BY SUM(seconds) DESC LIMIT ?3;";
	sqlite3_stmt *st;
	const unsigned char *txt;
	char app[MAXNAME];
	char dur[32];
	int64_t secs;
	int any = 0;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return;
	sqlite3_bind_text(st, 1, start, -1, SQLITE_STATIC);
	sqlite3_bind_text(st, 2, end, -1, SQLITE_STATIC);
	sqlite3_bind_int(st, 3, limit);
	while (sqlite3_step(st) == SQLITE_ROW) {
		if (!any) {
			printf("%-28s %s\n", "App", "Time");
			any = 1;
		}
		txt = sqlite3_column_text(st, 0);
		secs = sqlite3_column_int64(st, 1);
		copy_str(app, sizeof(app), txt ? (const char *)txt : "");
		format_duration(dur, sizeof(dur), secs);
		printf("%-28s %s\n", app, dur);
		if (show_titles && browser_app(app))
			print_titles(db, start, end, app, limit, 2);
	}
	sqlite3_finalize(st);
	if (!any)
		puts("no activity recorded");
}

static int
run_report(const struct report_opts *opts)
{
	sqlite3 *db = NULL;
	struct tm end_tm, start_tm;
	char start_day[DAYLEN], end_day[DAYLEN], head[64], dur[32];
	time_t now;
	int64_t total;

	if (open_db(opts->dbpath, &db) < 0)
		return -1;
	if (opts->day) {
		if (parse_day(opts->day, &end_tm) < 0) {
			sqlite3_close(db);
			errx(1, "invalid date: %s", opts->day);
		}
	} else {
		now = time(NULL);
		localtime_r(&now, &end_tm);
		end_tm.tm_hour = 12;
		end_tm.tm_isdst = -1;
	}
	strftime(end_day, sizeof(end_day), "%Y-%m-%d", &end_tm);
	if (opts->week) {
		start_tm = end_tm;
		start_tm.tm_mday -= 6;
		mktime(&start_tm);
		strftime(start_day, sizeof(start_day), "%Y-%m-%d", &start_tm);
		snprintf(head, sizeof(head), "%s to %s", start_day, end_day);
	} else {
		copy_str(start_day, sizeof(start_day), end_day);
		strftime(head, sizeof(head), "%a, %b %d", &end_tm);
	}
	if (opts->app) {
		printf("%s\n", head);
		print_app_filter(db, start_day, end_day, opts->app, opts->limit);
		sqlite3_close(db);
		return 0;
	}
	total = query_sum_range(db, start_day, end_day);
	format_duration(dur, sizeof(dur), total);
	printf("%s  %s\n\n", head, dur);
	print_week_chart(db, &end_tm);
	print_apps(db, start_day, end_day, opts->limit, opts->titles);
	sqlite3_close(db);
	return 0;
}

static int
parse_limit(const char *s)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno || *end != '\0' || v < 1 || v > 1000)
		errx(1, "invalid limit: %s", s);
	return (int)v;
}

static void
usage(void)
{
	fprintf(stderr, "usage: %s [daemon | [-htvw] [-a app] [-d date] [-f path] [-n limit]]\n",
	    program_invocation_short_name);
	exit(1);
}

static void
parse_opts(int argc, char **argv, struct report_opts *opts)
{
	int opt;

	while ((opt = getopt(argc, argv, "a:d:f:hn:tvw")) >= 0) {
		switch (opt) {
		case 'a':
			opts->app = optarg;
			break;
		case 'd':
			opts->day = optarg;
			break;
		case 'f':
			opts->dbpath = optarg;
			break;
		case 'h':
			usage();
			break;
		case 'n':
			opts->limit = parse_limit(optarg);
			break;
		case 't':
			opts->titles = 1;
			break;
		case 'v':
			puts("screentime " VERSION);
			exit(0);
		case 'w':
			opts->week = 1;
			break;
		default:
			usage();
			break;
		}
	}
	if (optind < argc)
		usage();
}

int
main(int argc, char **argv)
{
	struct report_opts opts;
	char dbpath[PATH_MAX];

	memset(&opts, 0, sizeof(opts));
	opts.limit = DEFAULTLIMIT;
	if (argc >= 2 && strcmp(argv[1], "daemon") == 0) {
		if (argc == 4 && strcmp(argv[2], "-f") == 0)
			opts.dbpath = argv[3];
		else if (argc != 2)
			usage();
		if (!opts.dbpath && default_db_path(dbpath, sizeof(dbpath)) < 0)
			errx(1, "cannot determine database path");
		if (!opts.dbpath)
			opts.dbpath = dbpath;
		return run_daemon(opts.dbpath) < 0 ? 1 : 0;
	}
	parse_opts(argc, argv, &opts);
	if (!opts.dbpath) {
		if (default_db_path(dbpath, sizeof(dbpath)) < 0)
			errx(1, "cannot determine database path");
		opts.dbpath = dbpath;
	}
	return run_report(&opts) < 0 ? 1 : 0;
}

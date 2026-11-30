/*
 *
 * Tomato Firmware
 * Copyright (C) 2006-2009 Jonathan Zarate
 *
 * Fixes/updates (C) 2018 - 2026 pedro
 * https://freshtomato.org/
 *
 */


#include "rc.h"

#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>
#include <arpa/inet.h>

/* needed by logmsg() */
#define LOGMSG_DISABLE	DISABLE_SYSLOG_OS
#define LOGMSG_NVDEBUG	"ddns_debug"


static int ddns_select_failover_wan(char *prefix, size_t prefix_sz, int *is_failover)
{
	unsigned int mwan_num, wan_unit;
	char p[16];
	char tmp[32];

	prefix[0] = '\0';
	if (is_failover)
		*is_failover = 0;

	mwan_num = mwan_active_num();
	if (mwan_num < 1)
		return 0;

	for (wan_unit = 1; wan_unit <= mwan_num; ++wan_unit) {
		get_wan_prefix((int)wan_unit, p, sizeof(p));
		if ((atoi(prefix_nvram_get(p, "weight", tmp, sizeof(tmp))) > 0) && check_wanup(p)) {
			strlcpy(prefix, p, prefix_sz);
			if (is_failover)
				*is_failover = 0;
			return (int)wan_unit;
		}
	}

	for (wan_unit = 1; wan_unit <= mwan_num; ++wan_unit) {
		get_wan_prefix((int)wan_unit, p, sizeof(p));
		if ((atoi(prefix_nvram_get(p, "weight", tmp, sizeof(tmp))) == 0) && check_wanup(p)) {
			strlcpy(prefix, p, prefix_sz);
			if (is_failover)
				*is_failover = 1;
			return (int)wan_unit;
		}
	}

	return 0;
}

static void clear_extip_cache(const char *name)
{
#ifdef TCONFIG_IPV6
	char s[128];
#endif

	f_write(name, NULL, 0, 0, 0);

#ifdef TCONFIG_IPV6
	snprintf(s, sizeof(s), "%s.4", name);
	f_write(s, NULL, 0, 0, 0);

	snprintf(s, sizeof(s), "%s.6", name);
	f_write(s, NULL, 0, 0, 0);
#endif
}

static void update(int num, int *dirty, int force)
{
	char config[2048];
	char *p;
	char *serv, *user, *pass, *host, *wild, *mx, *bmx, *cust;
	time_t t;
	struct tm *tm;
	int n, has_wan, active_unit, unit;
	char ddnsx[16];
	char ddnsx_path[32];
	char s[128];
	char v[128];
	char cache_fn[32];
	char conf_fn[32];
	char cache_nv[32];
	char msg_fn[32];
	char wan_fn[40];
	char fodelay_fn[40];
	char prev_wan[16];
	char ip[32];
	int exitcode, errors;
	int is_failover = 0;
	FILE *f;
	char prefix[] = "wanXX";

	logmsg(LOG_DEBUG, "*** %s: IN num=[%d] dirty=[%d] force=[%d]", __FUNCTION__, num, *dirty, force);

	snprintf(ddnsx, sizeof(ddnsx), "ddnsx%d", num);

	snprintf(s, sizeof(s), "ddns%d", num);
	eval("cru", "d", s);
	logmsg(LOG_DEBUG, "*** %s: cru d %s", __FUNCTION__, s);

	snprintf(s, sizeof(s), "ddnsf%d", num);
	eval("cru", "d", s);
	logmsg(LOG_DEBUG, "*** %s: cru d %s", __FUNCTION__, s);

	snprintf(ddnsx_path, sizeof(ddnsx_path), "/var/lib/mdu/%s", ddnsx);
	strlcpy(config, nvram_safe_get(ddnsx), sizeof(config));

	mkdir("/var/lib/mdu", 0700);
	snprintf(msg_fn, sizeof(msg_fn), "%s.msg", ddnsx_path);
	snprintf(fodelay_fn, sizeof(fodelay_fn), "%s.fodelay", ddnsx_path);

	if ((vstrsep(config, "<", &serv, &user, &host, &wild, &mx, &bmx, &cust) < 7) || (*serv == 0)) {
		logmsg(LOG_DEBUG, "*** %s: msg=''", __FUNCTION__);
		unlink(fodelay_fn);
		f_write(msg_fn, NULL, 0, 0, 0);
		return;
	}

	if ((pass = strchr(user, ':')) != NULL)
		*pass++ = 0;
	else
		pass = "";

	if (!wait_action_idle(10)) {
		logmsg(LOG_DEBUG, "*** %s: !wait_action_idle", __FUNCTION__);
		return;
	}

	snprintf(cache_nv, sizeof(cache_nv), "%s_cache", ddnsx);
	if (force) {
		logmsg(LOG_DEBUG, "*** %s: force=1", __FUNCTION__);
		nvram_set(cache_nv, "");
	}

	snprintf(s, sizeof(s), "ddns%d", num);
	simple_lock(s);

	strlcpy(ip, prefix_nvram_get(ddnsx, "ip", s, sizeof(s)), sizeof(ip));
	has_wan = 0;
	active_unit = 0;
	prefix[0] = '\0';

	if (strcmp(ip, "failover") == 0) {
		active_unit = ddns_select_failover_wan(prefix, sizeof(prefix), &is_failover);
		if (active_unit == 0) {
			unlink(fodelay_fn);
			logmsg(LOG_DEBUG, "*** %s: !check_wanup (failover)", __FUNCTION__);
			goto CLEANUP;
		}
		has_wan = 1;
		strlcpy(ip, get_wanip(prefix), sizeof(ip));
		logmsg(LOG_DEBUG, "*** %s: failover wan: %s ip: %s", __FUNCTION__, prefix, ip);
	}
	else if (strcmp(ip, "@failover") == 0) {
		active_unit = ddns_select_failover_wan(prefix, sizeof(prefix), &is_failover);
		if (active_unit == 0) {
			unlink(fodelay_fn);
			logmsg(LOG_DEBUG, "*** %s: !check_wanup (@failover)", __FUNCTION__);
			goto CLEANUP;
		}
		has_wan = 1;
		snprintf(ip, sizeof(ip), "@%d", active_unit);
		logmsg(LOG_DEBUG, "*** %s: failover ext checker wan: %s (%s)", __FUNCTION__, prefix, ip);
	}
	else {
		if (ip[0] == '@') {
			unit = atoi(ip + 1);
			if ((unit >= 1) && (unit <= MWAN_MAX)) {
				get_wan_prefix(unit, prefix, sizeof(prefix));
				has_wan = 1;
			}
			else
				strlcpy(prefix, "wan", sizeof(prefix));
		}
		else {
			for (n = 1; n <= MWAN_MAX; n++) {
				get_wan_prefix(n, v, sizeof(v));
				if (strcmp(ip, v) == 0) {
					strlcpy(prefix, ip, sizeof(prefix));
					has_wan = 1;
					break;
				}
			}
			if (!has_wan)
				strlcpy(prefix, "wan", sizeof(prefix)); /* default */
		}

		if (!check_wanup(prefix)) {
			if ((get_wanx_proto(prefix) != WP_DISABLED) || (ip[0] == 0)) {
				logmsg(LOG_DEBUG, "*** %s: !check_wanup", __FUNCTION__);
				goto CLEANUP;
			}
		}

		if ((ip[0] != '@') && (inet_addr(ip) == (in_addr_t) - 1)) {
			strlcpy(ip, get_wanip(prefix), sizeof(ip));
			logmsg(LOG_DEBUG, "*** %s: inet_addr ip: %s", __FUNCTION__, ip);
		}
	}

	snprintf(wan_fn, sizeof(wan_fn), "%s.wan", ddnsx_path);
	memset(prev_wan, 0, sizeof(prev_wan));
	f_read_string(wan_fn, prev_wan, sizeof(prev_wan));

	if (!is_failover) {
		unlink(fodelay_fn);
	}
	else {
		int delay_min = prefix_nvram_get_int(ddnsx, "fodelay", v, sizeof(v));
		if (delay_min < 0)
			delay_min = 0;
		else if (delay_min > 60)
			delay_min = 60;

		if ((delay_min > 0) && !force && (strcmp(prev_wan, prefix) != 0)) {
			long now = get_uptime();
			long delay_sec = (long)delay_min * 60;
			long since = 0;
			long elapsed;
			char *end;

			memset(v, 0, sizeof(v));
			if (f_read_string(fodelay_fn, v, sizeof(v)) > 0) {
				since = strtol(v, &end, 10);
				if ((end == v) || (*end != '\0') || (since <= 0) || (since > now))
					since = 0;
			}

			if (since == 0) {
				since = now;
				snprintf(v, sizeof(v), "%ld", since);
				f_write_string(fodelay_fn, v, 0, 0);
			}

			elapsed = now - since;
			if (elapsed < delay_sec) {
				long rem = delay_sec - elapsed;
				snprintf(v, sizeof(v), "Failover delay active (waiting %ldm %lds before updating).", rem / 60, rem % 60);
				f_write_string(msg_fn, v, FW_NEWLINE, 0);
				logmsg(LOG_DEBUG, "*** %s: %s", __FUNCTION__, v);
				goto CLEANUP;
			}

			unlink(fodelay_fn);
		}
		else {
			unlink(fodelay_fn);
		}
	}

	snprintf(s, sizeof(s), "%s.extip", ddnsx_path);

	/* copy content of nvram cache to a file cache; mdu decides whether it can be trusted */
	snprintf(cache_fn, sizeof(cache_fn), "%s.cache", ddnsx_path);
	f_write_string(cache_fn, nvram_safe_get(cache_nv), 0, 0);

	/* if nvram cache is empty, the 'Force next update' option is probably checked - reset also cache file .extip */
	if (strcmp(nvram_safe_get(cache_nv), "") == 0)
		clear_extip_cache(s);

	if (has_wan) {
		if (strcmp(prev_wan, prefix) != 0) {
			if (prev_wan[0] != '\0')
				clear_extip_cache(s);
			f_write_string(wan_fn, prefix, 0, 0);
		}
	}
	else
		unlink(wan_fn);

	if (!f_exists(msg_fn)) {
		logmsg(LOG_DEBUG, "*** %s: !f_exist(%s) - creating ...", __FUNCTION__, msg_fn);
		f_write(msg_fn, NULL, 0, 0, 0);
	}

	snprintf(conf_fn, sizeof(conf_fn), "%s.conf", ddnsx_path);
	if ((f = fopen(conf_fn, "w")) == NULL)
		goto CLEANUP;

	/* note: options not needed for the service are ignored by mdu */
	fprintf(f, "user %s\n"
	           "pass %s\n"
	           "host %s\n"
	           "addr %s\n"
	           "mx %s\n"
	           "backmx %s\n"
	           "wildcard %s\n"
	           "url %s\n"
	           "ahash %s\n"
	           "msg %s\n"
	           "cookie %s\n"
	           "addrcache %s\n"
	           "",
	           user,
	           pass,
	           host,
	           ip,
	           mx,
	           bmx,
	           wild,
	           cust,
	           cust,
	           msg_fn,
	           cache_fn,
	           s);

	if (has_wan)
		fprintf(f, "wan %s\n", prefix);

	if (nvram_get_int("debug_ddns"))
		fprintf(f, "dump /tmp/mdu%d-%s.txt\n", num, serv);

	fclose(f);

	logmsg(LOG_DEBUG, "*** mdu <<<<<<<");
	exitcode = eval("mdu", "--service", serv, "--conf", conf_fn);
	logmsg(LOG_DEBUG, "*** mdu >>>>>>> %s: service: %s config: %s; exitcode: %d", __FUNCTION__, serv, conf_fn, exitcode);

	snprintf(s, sizeof(s), "%s_errors", ddnsx);
	if ((exitcode == 1) || (exitcode == 2)) {
		if (force)
			errors = 0;
		else {
			errors = nvram_get_int(s) + 1;
			if (errors < 1)
				errors = 1;

			if (errors >= 10) { /* remove from cru, go to standby */
				nvram_unset(s);
				goto CLEANUP;
			}
		}
		snprintf(v, sizeof(v), "%d", errors);
		nvram_set(s, v);
		goto SCHED;
	}
	else {
		nvram_unset(s);
		errors = 0;
	}

	f_read_string(cache_fn, s, sizeof(s));
	if ((p = strchr(s, '\n')) != NULL)
		*p = 0;

	t = strtoul(s, &p, 10);
	if (*p != ',')
		goto CLEANUP;

	if (!nvram_match(cache_nv, s)) { /* nvram cache is different than this in file */
		nvram_set(cache_nv, s);

		if (prefix_nvram_get_int(ddnsx, "save", v, sizeof(v)) && (strstr(serv, "dyndns") == 0))
			*dirty = 1;
	}

	n = 28;
	if ((p = prefix_nvram_get(ddnsx, "refresh", v, sizeof(v))) && (*p))
		n = atoi(p);

	if (n) {
		logmsg(LOG_DEBUG, "*** %s: add scheduler [refresh DDNS server] ...", __FUNCTION__);

		if ((n < 0) || (n > 90))
			n = 28;

		t += (n * 86400); /* refresh every n days */
		
		/* fix: if time is in the past, make it current */
		time_t now = time(0) + (60 * 5);
		if (t < now)
			t = now;

		tm = localtime(&t);

		snprintf(s, sizeof(s), "ddnsf%d", num);
		snprintf(v, sizeof(v), "%d %d %d %d * ddns-update %d force", tm->tm_min, tm->tm_hour, tm->tm_mday, tm->tm_mon + 1, num);

		logmsg(LOG_DEBUG, "*** %s: cru a %s %s", __FUNCTION__, s, v);

		eval("cru", "a", s, v);
	}

	if (ip[0] == '@') {
SCHED:
		logmsg(LOG_DEBUG, "*** %s: add scheduler [external checker] ...", __FUNCTION__);

		snprintf(s, sizeof(s), "%s_cktime", ddnsx);
		n = ((nvram_get_int(s) ? nvram_get_int(s) : 10) + (errors * 2));
		if ((exitcode == 1) || (exitcode == 2)) {
			if (exitcode == 2) /* special case [update_dua()]: server down */
				n = 30;

			snprintf(s, sizeof(s), "#RETRY %d %d", n, errors); /* should be localized in basic-ddns.asp */
			f_write_string(msg_fn, s, FW_APPEND, 0);
			logmsg(LOG_DEBUG, "*** %s: msg='retry n=%d errors=%d'", __FUNCTION__, n, errors);
		}

		t = time(0) + (n * 60); /* minutes */
		tm = localtime(&t);

		snprintf(s, sizeof(s), "ddns%d", num);
		snprintf(v, sizeof(v), "%d * * * * ddns-update %d", tm->tm_min, num);

		logmsg(LOG_DEBUG, "*** %s: cru a %s %s", __FUNCTION__, s, v);

		eval("cru", "a", s, v);
	}

CLEANUP:
	snprintf(s, sizeof(s), "ddns%d", num);
	simple_unlock(s);

	logmsg(LOG_DEBUG, "*** %s: OUT", __FUNCTION__);
}

int ddns_update_main(int argc, char **argv)
{
	int num;
	int dirty;

	logmsg(LOG_DEBUG, "*** %s: args: %s %s", __FUNCTION__, (argc >= 2) ? argv[1] : "", (argc >= 3) ? argv[2] : "");

	dirty = 0;
	umask(077);

	if (argc == 1) {
		update(0, &dirty, 0);
		update(1, &dirty, 0);
#if !defined(TCONFIG_NVRAM_32K) && !defined(TCONFIG_OPTIMIZE_SIZE)
		update(2, &dirty, 0);
		update(3, &dirty, 0);
#endif
	}
	else if ((argc == 2) || (argc == 3)) {
		num = atoi(argv[1]);
		if ((num == 0) || (num == 1)
#if !defined(TCONFIG_NVRAM_32K) && !defined(TCONFIG_OPTIMIZE_SIZE)
		    || (num == 2) || (num == 3)
#endif
		   )
			update(num, &dirty, ((argc == 3) && (strcmp(argv[2], "force") == 0)));
	}
	if (dirty)
		nvram_commit_x();

	return 0;
}

void start_ddns(void)
{
	logmsg(LOG_DEBUG, "*** %s: IN", __FUNCTION__);

	if ((pidof("ddns-update") > 0) || (pidof("mdu") > 0))
		stop_ddns();

	/* cleanup */
	simple_unlock("ddns0");
	simple_unlock("ddns1");
#if !defined(TCONFIG_NVRAM_32K) && !defined(TCONFIG_OPTIMIZE_SIZE)
	simple_unlock("ddns2");
	simple_unlock("ddns3");
#endif
	nvram_unset("ddnsx0_errors");
	nvram_unset("ddnsx1_errors");
#if !defined(TCONFIG_NVRAM_32K) && !defined(TCONFIG_OPTIMIZE_SIZE)
	nvram_unset("ddnsx2_errors");
	nvram_unset("ddnsx3_errors");
#endif

	xstart("ddns-update");

	logmsg(LOG_INFO, "ddns is started");
}

void stop_ddns(void)
{
	int m = 15;
	int had_mdu;

	logmsg(LOG_DEBUG, "*** %s: IN", __FUNCTION__);

	eval("cru", "d", "ddns0");
	eval("cru", "d", "ddns1");
#if !defined(TCONFIG_NVRAM_32K) && !defined(TCONFIG_OPTIMIZE_SIZE)
	eval("cru", "d", "ddns2");
	eval("cru", "d", "ddns3");
#endif
	eval("cru", "d", "ddnsf0");
	eval("cru", "d", "ddnsf1");
#if !defined(TCONFIG_NVRAM_32K) && !defined(TCONFIG_OPTIMIZE_SIZE)
	eval("cru", "d", "ddnsf2");
	eval("cru", "d", "ddnsf3");
#endif

	killall("ddns-update", SIGKILL);

	/* prevent mdu from leaving unwanted routing (only in MultiWAN mode) */
	if (mwan_active_num() > 1 && pidof("mdu") > 0 && !nvram_get_int("g_upgrade") && !nvram_get_int("g_reboot")) {
		f_write_string(MDU_STOP_FN, "1", 0, 0); /* create stop file */
		while (pidof("mdu") > 0 && (m-- > 0)) {
			logmsg(LOG_DEBUG, "*** %s: waiting for mdu to end, %d secs left ...", __FUNCTION__, m);
			sleep(1);
		}
	}
	had_mdu = (pidof("mdu") > 0);
	killall("mdu", SIGKILL);
	if (had_mdu && (mwan_active_num() > 1))
		eval("ip", "-4", "route", "flush", "proto", "98");

	logmsg(LOG_INFO, "ddns is stopped");
}

void ddns_check_failover_delay(void)
{
#if !defined(TCONFIG_NVRAM_32K) && !defined(TCONFIG_OPTIMIZE_SIZE)
	int clients_num = 4;
#else
	int clients_num = 2;
#endif
	int num, delay_min;
	char ddnsx[16];
	char fodelay_fn[40];
	char v[32];
	char num_s[8];
	long now, since;
	char *end;

	now = get_uptime();

	for (num = 0; num < clients_num; ++num) {
		snprintf(ddnsx, sizeof(ddnsx), "ddnsx%d", num);
		snprintf(fodelay_fn, sizeof(fodelay_fn), "/var/lib/mdu/%s.fodelay", ddnsx);
		if (!f_exists(fodelay_fn))
			continue;

		delay_min = prefix_nvram_get_int(ddnsx, "fodelay", v, sizeof(v));
		if (delay_min < 0)
			delay_min = 0;
		else if (delay_min > 60)
			delay_min = 60;

		since = 0;
		memset(v, 0, sizeof(v));
		if (f_read_string(fodelay_fn, v, sizeof(v)) > 0) {
			since = strtol(v, &end, 10);
			if ((end == v) || (*end != '\0'))
				since = 0;
		}

		if ((delay_min <= 0) || (since <= 0) || (since > now) || ((now - since) >= ((long)delay_min * 60))) {
			snprintf(num_s, sizeof(num_s), "%d", num);
			xstart("ddns-update", num_s);
		}
	}
}

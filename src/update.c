#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include "update.h"
#include <sodium.h>

static int run_argv(char *const argv[]);

#ifndef MILNA_PUBKEY
#define MILNA_PUBKEY 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, \
                     0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0
#endif
static const unsigned char SIGN_PUBKEY[32] = { MILNA_PUBKEY };

static int signing_enabled(void) {
	for (int i = 0; i < 32; i++) if (SIGN_PUBKEY[i]) return 1;
	return 0;
}

static int signify_sig_bytes(const char *path, unsigned char sig[64]) {
	FILE *f = fopen(path, "rb");
	if (!f) return -1;
	char line[512]; int got = 0;
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, "untrusted comment:", 18)) continue;
		char *nl = strpbrk(line, "\r\n"); if (nl) *nl = 0;
		unsigned char raw[128]; size_t rawlen = 0;
		if (sodium_base642bin(raw, sizeof(raw), line, strlen(line),
		        NULL, &rawlen, NULL, sodium_base64_VARIANT_ORIGINAL) != 0)
			break;
		if (rawlen != 2 + 8 + 64) break;
		memcpy(sig, raw + 10, 64);
		got = 1; break;
	}
	fclose(f);
	return got ? 0 : -1;
}

static int verify_file(const char *file, const char *sigpath) {
	if (!signing_enabled()) return 0;
	unsigned char sig[64];
	if (signify_sig_bytes(sigpath, sig) != 0) {
		fprintf(stderr, "[milna] update: signature file missing/invalid\n");
		return -1;
	}
	FILE *f = fopen(file, "rb");
	if (!f) return -1;
	fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
	if (sz <= 0 || sz > 64 * 1024 * 1024) { fclose(f); return -1; }
	unsigned char *buf = malloc((size_t)sz);
	if (!buf) { fclose(f); return -1; }
	size_t rd = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	if (rd != (size_t)sz) { free(buf); return -1; }
	int ok = crypto_sign_verify_detached(sig, buf, (size_t)sz,
	                                      SIGN_PUBKEY) == 0;
	free(buf);
	if (!ok) fprintf(stderr, "[milna] update: SIGNATURE VERIFY FAILED — "
	                 "refusing to install\n");
	return ok ? 0 : -1;
}

static int fetch_and_verify(const char *url, const char *localfile) {
	if (!signing_enabled()) return 0;
	char sigurl[1300], sigfile[1200];
	snprintf(sigurl, sizeof(sigurl), "%s.sig", url);
	snprintf(sigfile, sizeof(sigfile), "%s.sig", localfile);
	char *sv[] = { (char*)"curl", (char*)"-fsSL", (char*)"--max-time",
	               (char*)"30", sigurl, (char*)"-o", sigfile, NULL };
	if (run_argv(sv) != 0) {
		fprintf(stderr, "[milna] update: could not fetch signature %s\n",
		        sigurl);
		return -1;
	}
	int r = verify_file(localfile, sigfile);
	remove(sigfile);
	return r;
}

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
#ifndef __APPLE__
static void *update_run_blocking_thunk(void *a);
#endif

#ifdef _WIN32
#include <windows.h>
#define PLAT "windows"
#define EXE  ".exe"
#elif defined(__APPLE__)
#include <unistd.h>
#include <sys/stat.h>
#include <mach-o/dyld.h>
#define PLAT "macos"
#define EXE  ""
#else
#include <unistd.h>
#include <sys/stat.h>
#include <limits.h>
#define PLAT "linux"
#define EXE  ""
#endif

#define VER_URL  "https://mi.rsap.sh/version"
#define BIN_BASE "https://mi.rsap.sh/milna-"

static char g_self[1024];
static char g_new[1024];

static int bundle_path(char *out, size_t cap) {
#ifdef __APPLE__
	const char *marker = ".app/Contents/MacOS/";
	char tmp[1024];
	snprintf(tmp, sizeof(tmp), "%s", g_self);
	char *p = strstr(tmp, marker);
	if (!p) return 0;
	p[4] = 0;
	snprintf(out, cap, "%s", tmp);
	return 1;
#else
	(void)out; (void)cap; return 0;
#endif
}
static volatile int g_ready;
static char g_latest[32];
static char g_localver[32];

const char *update_latest_version(void) {
	static char copy[32];
	pthread_mutex_lock(&g_mu);
	int r = g_ready;
	if (r) snprintf(copy, sizeof(copy), "%s", g_latest);
	pthread_mutex_unlock(&g_mu);
	return r ? copy : NULL;
}
int update_ready(void) {
	pthread_mutex_lock(&g_mu);
	int r = g_ready;
	pthread_mutex_unlock(&g_mu);
	return r;
}

static void self_path(char *out, size_t cap) {
#ifdef _WIN32
	DWORD n = GetModuleFileNameA(NULL, out, (DWORD)cap);
	if (n == 0 || n >= cap) out[0] = 0;
#elif defined(__APPLE__)
	char raw[1024]; uint32_t sz = sizeof(raw);
	if (_NSGetExecutablePath(raw, &sz) != 0) { out[0] = 0; return; }

	if (!realpath(raw, out)) snprintf(out, cap, "%s", raw);
#else
	ssize_t n = readlink("/proc/self/exe", out, cap - 1);
	if (n <= 0) out[0] = 0; else out[n] = 0;
#endif
}

#ifdef _WIN32
#include <process.h>
static int run_argv(char *const argv[]) {

	intptr_t r = _spawnvp(_P_WAIT, argv[0], (const char *const *)argv);
	return r == 0 ? 0 : -1;
}
#else
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
static int run_argv(char *const argv[]) {
	pid_t pid;
	if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0)
		return -1;
	int st = 0;
	if (waitpid(pid, &st, 0) < 0) return -1;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}
#endif

static int fetch_version(char *buf, size_t cap) {
	char vp[1100]; snprintf(vp, sizeof(vp), "%s.ver", g_self);
	char *argv[] = { (char*)"curl", (char*)"-fsSL", (char*)"--max-time",
	                 (char*)"8", (char*)VER_URL, (char*)"-o", vp, NULL };
	if (run_argv(argv) != 0) { remove(vp); return -1; }
	FILE *f = fopen(vp, "r");
	if (!f) return -1;
	if (!fgets(buf, (int)cap, f)) { fclose(f); remove(vp); return -1; }
	fclose(f); remove(vp);
	char *nl = strpbrk(buf, "\r\n"); if (nl) *nl = 0;
	return buf[0] ? 0 : -1;
}

static int valid_ver(const char *s) {
	int digits = 0;
	for (const char *p = s; *p; p++) {
		if (*p >= '0' && *p <= '9') digits++;
		else if (*p != '.') return 0;
	}
	return digits > 0 && strlen(s) < 24;
}
static int newer(const char *remote, const char *local) {
	if (!valid_ver(remote)) return 0;
	int ra, rb = 0, la, lb = 0;
	ra = atoi(remote);
	const char *rd = strchr(remote, '.'); if (rd) rb = atoi(rd + 1);
	la = atoi(local);
	const char *ld = strchr(local, '.'); if (ld) lb = atoi(ld + 1);
	if (ra != la) return ra > la;
	return rb > lb;
}

void update_run_blocking(void) {
	const char *local = g_localver;
	char remote[32];
	if (fetch_version(remote, sizeof(remote)) != 0) {
		fprintf(stderr, "[milna] update: version check failed (no net / "
		        "url unreachable)\n");
		return;
	}
	fprintf(stderr, "[milna] update: local=%s remote=%s\n", local, remote);
	if (!newer(remote, local)) {
		fprintf(stderr, "[milna] update: already current\n");
		return;
	}
	fprintf(stderr, "[milna] update: downloading %s%s%s ...\n",
	        BIN_BASE, PLAT, EXE);
	char url[1200];
#ifdef __APPLE__
	char bp[1024];
	int in_bundle = bundle_path(bp, sizeof(bp));
	if (in_bundle) {

		snprintf(url, sizeof(url), "%smacos-app.zip", BIN_BASE);
		char zip[1100]; snprintf(zip, sizeof(zip), "%s.zip", g_new);
		char *dz[] = { (char*)"curl", (char*)"-fsSL", (char*)"--max-time",
		               (char*)"180", url, (char*)"-o", zip, NULL };
		fprintf(stderr, "[milna] update: bundle mode, fetching %s\n", url);
		if (run_argv(dz) != 0) {
			fprintf(stderr, "[milna] update: DOWNLOAD FAILED — is "
			        "milna-macos-app.zip on the vps?\n");
			remove(zip); return;
		}

		char *xz[] = { (char*)"xattr", (char*)"-d",
		               (char*)"com.apple.quarantine", zip, NULL };
		run_argv(xz);

		if (fetch_and_verify(url, zip) != 0) {
			remove(zip); return;
		}
		pthread_mutex_lock(&g_mu);
		snprintf(g_latest, sizeof(g_latest), "%s", remote);
		g_ready = 1;
		pthread_mutex_unlock(&g_mu);
		fprintf(stderr, "[milna] update: %s (bundle) downloaded, banner "
		        "will show\n", remote);
		return;
	}
#endif
	snprintf(url, sizeof(url), "%s%s%s", BIN_BASE, PLAT, EXE);
	char *dargv[] = { (char*)"curl", (char*)"-fsSL", (char*)"--max-time",
	                  (char*)"120", url, (char*)"-o", g_new, NULL };
	if (run_argv(dargv) != 0) {
		fprintf(stderr, "[milna] update: DOWNLOAD FAILED — is %s "
		        "uploaded to the vps?\n", url);
		remove(g_new); return;
	}

	if (fetch_and_verify(url, g_new) != 0) {
		remove(g_new); return;
	}
#ifndef _WIN32
	chmod(g_new, 0755);

	char *xargv[] = { (char*)"xattr", (char*)"-d",
	                  (char*)"com.apple.quarantine", g_new, NULL };
	run_argv(xargv);
#endif
	pthread_mutex_lock(&g_mu);
	snprintf(g_latest, sizeof(g_latest), "%s", remote);
	g_ready = 1;
	pthread_mutex_unlock(&g_mu);
	fprintf(stderr, "[milna] update: %s downloaded, banner will show\n", remote);
	return;
}

void update_init(const char *local_version) {
	self_path(g_self, sizeof(g_self));
	if (!g_self[0]) return;
	snprintf(g_new, sizeof(g_new), "%s.new", g_self);
	fprintf(stderr, "[milna] update_init: self=%s\n", g_self);

#ifdef __APPLE__

	{
		char bp[1024];
		char zip[1100]; snprintf(zip, sizeof(zip), "%s.zip", g_new);
		FILE *z = fopen(zip, "rb");
		if (z && bundle_path(bp, sizeof(bp))) {
			fclose(z);
			fprintf(stderr, "[milna] update: staged bundle zip found, "
			        "launching swap helper for %s\n", bp);

			char hp[] = "/tmp/milna_update.XXXXXX";
			int hfd = mkstemp(hp);
			FILE *h = (hfd >= 0) ? fdopen(hfd, "w") : NULL;
			if (h) {
				fchmod(hfd, 0700);

				fprintf(h,
				    "#!/bin/sh\n"
				    "pid=\"$1\"; app=\"$2\"; zip=\"$3\"\n"
				    "for i in $(seq 1 50); do kill -0 \"$pid\" 2>/dev/null || break; sleep 0.1; done\n"
				    "tmp=$(mktemp -d /tmp/milna.XXXXXX) || exit 1\n"
				    "if ! /usr/bin/unzip -oq \"$zip\" -d \"$tmp\"; then rm -rf \"$tmp\"; exit 1; fi\n"
				    "newapp=$(find \"$tmp\" -maxdepth 2 -name '*.app' -type d | head -1)\n"
				    "[ -n \"$newapp\" ] || { rm -rf \"$tmp\"; exit 1; }\n"
				    "/usr/bin/xattr -cr \"$newapp\" 2>/dev/null\n"
				    "rm -rf \"$app.old\"\n"
				    "mv \"$app\" \"$app.old\" 2>/dev/null\n"
				    "if ! mv \"$newapp\" \"$app\"; then mv \"$app.old\" \"$app\"; rm -rf \"$tmp\"; exit 1; fi\n"
				    "/usr/bin/codesign --force --deep --sign - \"$app\" 2>/dev/null\n"
				    "rm -rf \"$app.old\" \"$tmp\" \"$zip\"\n"
				    "/usr/bin/open \"$app\"\n");
				fclose(h);

				char pidbuf[16];
				snprintf(pidbuf, sizeof(pidbuf), "%d", (int)getpid());
				char *hv[] = { (char*)"/bin/sh", hp, pidbuf, bp, zip, NULL };
				pid_t child = fork();
				if (child == 0) {
					setsid();
					execv("/bin/sh", hv);
					_exit(127);
				}
				fprintf(stderr, "[milna] update: helper spawned, quitting "
				        "for bundle swap\n");
				_exit(0);
			}
		} else if (z) fclose(z);
	}
#endif

	FILE *t = fopen(g_new, "rb");
	fprintf(stderr, "[milna] update_init: pending .new %s\n",
	        t ? "FOUND — promoting" : "none");
	if (t) {
		fclose(t);
#ifdef _WIN32
		char old[1100]; snprintf(old, sizeof(old), "%s.old", g_self);
		remove(old);
		MoveFileA(g_self, old);
		if (MoveFileA(g_new, g_self) == 0)
			MoveFileA(old, g_self);
		else

			;
#else
		if (rename(g_new, g_self) != 0) {
			fprintf(stderr, "[milna] update: PROMOTE FAILED (%s) — is %s "
			        "in a writable location (not /Applications)?\n",
			        strerror(errno), g_self);
		} else {

			fprintf(stderr, "[milna] update: promoted, relaunching\n");
#ifdef __APPLE__

			{
				char bundle[1024];
				snprintf(bundle, sizeof(bundle), "%s", g_self);
				char *p = strstr(bundle, ".app/Contents/MacOS/");
				if (p) {
					p[4] = 0;

					char *cs[] = { (char*)"codesign", (char*)"--force",
					               (char*)"--sign", (char*)"-", bundle, NULL };
					int rc = run_argv(cs);
					fprintf(stderr, "[milna] update: re-signed bundle "
					        "(%s, rc=%d)\n", bundle, rc);
				}
			}
#endif
			char *av[] = { g_self, NULL };
			execv(g_self, av);
			fprintf(stderr, "[milna] update: re-exec failed (%s)\n",
			        strerror(errno));
		}
#endif
	}

	snprintf(g_localver, sizeof(g_localver), "%s", local_version);
}

#ifdef __APPLE__

void update_dispatch_bg(void);
#endif

void update_check_async(void) {
	static int started;
	if (started) return;
	started = 1;
	fprintf(stderr, "[milna] update: checking (local=%s)\n", g_localver);
#ifdef __APPLE__
	update_dispatch_bg();
#else
	pthread_t th;
	if (pthread_create(&th, NULL,
	        (void *(*)(void *))(void *)update_run_blocking_thunk, NULL) == 0)
		pthread_detach(th);
#endif
}

#ifndef __APPLE__

static void *update_run_blocking_thunk(void *a) {
	(void)a; update_run_blocking(); return NULL;
}
#endif

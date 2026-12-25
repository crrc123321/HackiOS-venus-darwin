// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * libdarwin-mictuning.dylib: redirect Apple's iPhone 11 (N104) microphone .austrip tunings in
 * audiomxd/mediaserverd to /darwin/tunings/ where every DSP strip effect (AULoudnessNormalizer,
 * AUMeisterStueck, AUControlFreak, AUToneMeister, AUbeam) has bypass=1.
 *
 * Without this, mediaserverd runs multi-band compression and automatic loudness normalization tuned
 * for an iPhone 11 4-mic array over Xiaomi Mi 11's single hardware mic, inflating the quiet floor
 * into audible hiss and causing severe pumping/radio coloration on speech and low frequencies.
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TUNINGS_ROOT  "/Library/Audio/Tunings/"
#define REDIRECT_DIR  "/darwin/tunings/"

static void
say(const char *format, ...)
{
	char line[384];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, strlen(line));
		close(fd);
	}
}

static const char *
redirect_path(const char *path, char *buf, size_t len, bool log_redirect)
{
	static const size_t root_len = sizeof(TUNINGS_ROOT) - 1;
	const char *model_slash, *base;
	size_t base_len;
	static int logged;

	if (path == NULL || strncmp(path, TUNINGS_ROOT, root_len) != 0) {
		return path;
	}
	model_slash = strchr(path + root_len, '/');
	if (model_slash == NULL || model_slash == path + root_len || strncmp(model_slash, "/VAD/", 5) != 0) {
		return path;
	}
	base = model_slash + 5;
	if (strchr(base, '/') != NULL) {
		return path;
	}
	base_len = strlen(base);
	if (base_len < 8 || strcmp(base + base_len - 8, ".austrip") != 0 || strstr(base, "_mic_") == NULL) {
		return path;
	}
	if (snprintf(buf, len, REDIRECT_DIR "%s", base) >= (int)len) {
		return path;
	}
	if (access(buf, R_OK) != 0) {
		return path;
	}
	if (log_redirect && logged < 64) {
		logged++;
		say("darwin: mictuning: %s -> %s\n", path, buf);
	}
	return buf;
}

static int
watched_open(const char *path, int oflag, ...)
{
	char buf[256];
	const char *target = redirect_path(path, buf, sizeof(buf), true);

	if (oflag & O_CREAT) {
		va_list ap;
		mode_t mode;

		va_start(ap, oflag);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
		return open(target, oflag, mode);
	}
	return open(target, oflag);
}

static FILE *
watched_fopen(const char *path, const char *mode)
{
	char buf[256];

	return fopen(redirect_path(path, buf, sizeof(buf), true), mode);
}

static int
watched_stat(const char *path, struct stat *sb)
{
	char buf[256];

	return stat(redirect_path(path, buf, sizeof(buf), false), sb);
}

static int
watched_lstat(const char *path, struct stat *sb)
{
	char buf[256];

	return lstat(redirect_path(path, buf, sizeof(buf), false), sb);
}

static int
watched_access(const char *path, int mode)
{
	char buf[256];

	return access(redirect_path(path, buf, sizeof(buf), false), mode);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} interposed[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)watched_open, (const void *)open },
	{ (const void *)watched_fopen, (const void *)fopen },
	{ (const void *)watched_stat, (const void *)stat },
	{ (const void *)watched_lstat, (const void *)lstat },
	{ (const void *)watched_access, (const void *)access },
};

__attribute__((constructor))
static void
mictuning_init(void)
{
	const char *name = getprogname();

	if (name != NULL && (strcmp(name, "audiomxd") == 0 || strcmp(name, "mediaserverd") == 0)) {
		say("darwin: mictuning: active in %s\n", name);
	}
}

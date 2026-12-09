#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static int is_printable_str(const char *buf, size_t len) {
	if (len == 0) return 0;
	size_t n = (buf[len - 1] == '\0') ? len - 1 : len;
	if (n == 0) return 0;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)buf[i];
		if (c < 0x20 || c > 0x7e) return 0;
	}
	return 1;
}

static int read_sysctl(const char *name) {
	size_t sz = 0;
	if (sysctlbyname(name, NULL, &sz, NULL, 0) != 0) {
		fprintf(stderr, "sysctlbyname(%s): %s\n", name, strerror(errno));
		return 1;
	}
	if (sz == 0) {
		printf("%s: (empty)\n", name);
		return 0;
	}
	char *buf = malloc(sz + 1);
	if (!buf) return 1;
	memset(buf, 0, sz + 1);
	if (sysctlbyname(name, buf, &sz, NULL, 0) != 0) {
		fprintf(stderr, "sysctlbyname(%s): %s\n", name, strerror(errno));
		free(buf);
		return 1;
	}
	if (sz == sizeof(int32_t) && !is_printable_str(buf, sz)) {
		int32_t v = 0;
		memcpy(&v, buf, sizeof(v));
		printf("%s: %d\n", name, v);
	} else if (sz == sizeof(int64_t) && !is_printable_str(buf, sz)) {
		int64_t v = 0;
		memcpy(&v, buf, sizeof(v));
		printf("%s: %lld\n", name, (long long)v);
	} else {
		printf("%s: %.*s\n", name, (int)sz, buf);
	}
	free(buf);
	return 0;
}

static int write_sysctl_int(const char *arg) {
	const char *eq = strchr(arg, '=');
	if (!eq || eq == arg || eq[1] == '\0') {
		fprintf(stderr, "usage: d2s-sysctl -w name=intval\n");
		return 1;
	}
	char name[256];
	size_t nlen = (size_t)(eq - arg);
	if (nlen >= sizeof(name)) return 1;
	memcpy(name, arg, nlen);
	name[nlen] = '\0';

	int32_t val = (int32_t)strtol(eq + 1, NULL, 0);
	if (sysctlbyname(name, NULL, NULL, &val, sizeof(val)) != 0) {
		fprintf(stderr, "sysctlbyname(-w %s=%d): %s\n", name, val, strerror(errno));
		return 1;
	}
	printf("%s -> %d\n", name, val);
	return 0;
}

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: %s [-w name=intval | name ...]\n", argv[0]);
		return 1;
	}
	if (strcmp(argv[1], "-w") == 0) {
		int rc = 0;
		for (int i = 2; i < argc; i++) rc |= write_sysctl_int(argv[i]);
		return rc;
	}
	int rc = 0;
	for (int i = 1; i < argc; i++) rc |= read_sysctl(argv[i]);
	return rc;
}

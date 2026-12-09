#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void
say(const char *fmt, ...)
{
	char line[360], out[400];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	snprintf(out, sizeof(out), "d2s-sshd: %s", line);
	(void)sysctlbyname("kern.hakios.say", NULL, NULL, out, strlen(out));
}

static void *
pipe_reader(void *arg)
{
	int fd = *(int *)arg;
	free(arg);
	char buf[256];
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
		buf[n] = '\0';
		/* strip trailing newlines */
		while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
			buf[--n] = '\0';
		}
		if (n > 0) {
			say("db: %s", buf);
		}
	}
	close(fd);
	return NULL;
}

static void *
sshd_thread(void *arg)
{
	(void)arg;
	sleep(2);
	say("init in pid=%d uid=%d euid=%d", (int)getpid(), (int)getuid(), (int)geteuid());
	(void)chmod("/private/var/root", 0750);
	(void)chmod("/private/var/root/.ssh", 0700);
	(void)chmod("/private/var/root/.ssh/authorized_keys", 0600);
	(void)chmod("/private/etc/dropbear", 0700);
	(void)chmod("/private/etc/dropbear/dropbear_ed25519_host_key", 0600);
	(void)chmod("/usr/local/bin/dropbear", 0755);
	(void)chmod("/bin/sh", 0755);
	(void)symlink("/usr/local/bin/dropbear", "/usr/local/bin/scp");
	(void)symlink("/usr/local/bin/dropbear", "/usr/local/bin/dropbearkey");

	char *argv[] = {
		"/usr/local/bin/dropbear",
		"-F", "-E",
		"-p", "22",
		"-r", "/private/etc/dropbear/dropbear_ed25519_host_key",
		NULL
	};

	for (int tries = 0; tries < 10; tries++) {
		int pfd[2] = { -1, -1 };
		posix_spawn_file_actions_t fa;
		posix_spawn_file_actions_init(&fa);
		if (pipe(pfd) == 0) {
			posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);
			posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
			posix_spawn_file_actions_addclose(&fa, pfd[0]);
			posix_spawn_file_actions_addclose(&fa, pfd[1]);
		}
		pid_t pid = 0;
		int rc = posix_spawn(&pid, "/usr/local/bin/dropbear", &fa, NULL, argv, environ);
		posix_spawn_file_actions_destroy(&fa);
		if (pfd[1] >= 0) close(pfd[1]);
		if (rc != 0) {
			if (pfd[0] >= 0) close(pfd[0]);
			say("posix_spawn failed rc=%d (%s)", rc, strerror(rc));
			sleep(5);
			continue;
		}
		say("dropbear started pid=%d on port 22", (int)pid);
		if (pfd[0] >= 0) {
			int *fdp = malloc(sizeof(int));
			if (fdp) {
				*fdp = pfd[0];
				pthread_t rth;
				if (pthread_create(&rth, NULL, pipe_reader, fdp) == 0) {
					pthread_detach(rth);
				} else {
					close(pfd[0]);
					free(fdp);
				}
			} else {
				close(pfd[0]);
			}
		}
		int st = 0;
		(void)waitpid(pid, &st, 0);
		say("dropbear pid=%d exited status=0x%x, restarting", (int)pid, st);
		sleep(3);
	}
	return NULL;
}

__attribute__((constructor)) static void
d2s_sshd_init(void)
{
	if (getuid() != 0) return;
	static int started = 0;
	if (started) return;
	started = 1;
	pthread_t th;
	if (pthread_create(&th, NULL, sshd_thread, NULL) == 0) {
		pthread_detach(th);
	}
}

/* Speech transport for xzile and xzile-speech. No audio dependencies. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "speech_client.h"

static volatile sig_atomic_t peer;

static void
stop (int sig)
{
	int saved = errno;
	if (write (peer, "S", 1) != 1)
		_exit (1);
	errno = saved;
}

int
speech_connect (const char *path, char request)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	if (strlen (path) >= sizeof addr.sun_path) {
		puts ("@xzs error Speech socket path too long");
		return 1;
	}
	strcpy (addr.sun_path, path);
	int fd = socket (AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0 || connect (fd, (struct sockaddr *) &addr, sizeof addr) != 0) {
		printf ("@xzs error Cannot connect to speech service: %s\n", strerror (errno));
		return 1;
	}
	peer = fd;
	signal (SIGUSR1, stop);
	struct pollfd p = { fd, POLLIN, 0 };
	bool first = true;
	for (;;) {
		char buf[4096];
		int rc = poll (&p, 1, 30000);
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc <= 0)
			break;
		ssize_t n = read (fd, buf, sizeof buf);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (first && buf[0] == '?') {
			first = false;
			if (write (fd, &request, 1) != 1)
				break;
			continue;
		}
		first = false;
		unsigned char status = buf[n - 1];
		bool done = status <= 1;
		if (fwrite (buf, 1, n - done, stdout) != (size_t) (n - done) || fflush (stdout) != 0)
			return 1;
		if (done)
			return status;
	}
	puts ("\n@xzs error Speech service disconnected");
	return 1;
}

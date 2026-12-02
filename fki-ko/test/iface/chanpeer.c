// SPDX-License-Identifier: GPL-2.0-only
/*
 * Linux's end of byte channel 1 for run.sh (the group chan): a process with the channel's device open, as any Linux
 * program has one, while ifacetest's main.c is the foreign kernel at the other end.
 *   chanpeer DEVICE
 * It opens DEVICE (a second open must be refused while it has it), prints "open", then: reads what the foreign end
 * writes (asleep in read() until then) and writes it back; 300 ms later writes "late"; reads until the end of the
 * stream, which is the foreign end's close. Each step waits 10 seconds at most. Exit status 0 when all went so.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	struct pollfd p = { .events = POLLIN };
	char b[256];
	long n, r;
	int fd, second, bad = 0;

	if (argc != 2) { fprintf(stderr, "usage: chanpeer DEVICE\n"); return 2; }
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(argv[1]); return 2; }
	second = open(argv[1], O_RDWR | O_CLOEXEC);
	printf("%s: a second open of %s while it is open: %s\n", second < 0 && errno == EBUSY ? "ok" : "FAIL", argv[1],
	    second < 0 ? strerror(errno) : "opened");
	bad |= !(second < 0 && errno == EBUSY);
	p.fd = fd;
	r = poll(&p, 1, 0);
	printf("%s: before the foreign end is open: poll() = %ld, events %#x (nothing to read, no end of the stream)\n",
	    r == 0 ? "ok" : "FAIL", r, (unsigned)p.revents);
	bad |= r != 0;
	puts("open"); fflush(stdout);
	alarm(10);
	n = read(fd, b, sizeof(b));	/* asleep here when the foreign end writes */
	printf("%s: read() = %ld bytes from the foreign end: \"%.*s\"\n", n > 0 ? "ok" : "FAIL", n, n > 0 ? (int)n : 0, b);
	if (n <= 0) return 1;
	r = write(fd, b, n);
	printf("%s: write() of the same bytes back = %ld\n", r == n ? "ok" : "FAIL", r);
	bad |= r != n;
	usleep(300000);
	r = write(fd, "late", 4);
	printf("%s: 300 ms later, write() of 4 bytes = %ld\n", r == 4 ? "ok" : "FAIL", r);
	bad |= r != 4;
	alarm(10);
	n = read(fd, b, sizeof(b));	/* asleep here when the foreign end closes */
	r = poll(&p, 1, 0);
	printf("%s: after the foreign end's close: read() = %ld (the end of the stream), poll() events %#x (POLLHUP)\n",
	    n == 0 && r == 1 && (p.revents & POLLHUP) ? "ok" : "FAIL", n, (unsigned)p.revents);
	bad |= !(n == 0 && r == 1 && (p.revents & POLLHUP));
	r = write(fd, "x", 1);
	printf("%s: a write() then: %s\n", r < 0 && errno == EPIPE ? "ok" : "FAIL", r < 0 ? strerror(errno) : "taken");
	bad |= !(r < 0 && errno == EPIPE);
	return bad;
}

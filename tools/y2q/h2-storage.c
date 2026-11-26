// SPDX-License-Identifier: GPL-2.0-only
/* Bounded, file-only persistence test for the H2 UFS/ext4 baseline.
 * No block devices, partition operations, cache dropping or forced resets.
 * Retain each run so that a later boot can verify its durable contents.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef H2_ROOT
#define H2_ROOT "/newroot/var/lib/y2q-h2"
#endif
#define CHUNK (1024 * 1024)
#define TOTAL (64ULL * 1024 * 1024)

static void fail(const char *what)
{
	perror(what);
	exit(EXIT_FAILURE);
}

static uint64_t mix(uint64_t x)
{
	x += UINT64_C(0x9e3779b97f4a7c15);
	x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
	return x ^ (x >> 31);
}

static void pattern(uint8_t *buffer, uint64_t seed, uint64_t offset)
{
	size_t i;
	unsigned int j;

	for (i = 0; i < CHUNK; i += 8) {
		uint64_t value = mix(seed ^ ((offset + i) / 8));
		for (j = 0; j < 8; j++)
			buffer[i + j] = value >> (8 * j);
	}
}

/* Walk every component without following symlinks. */
static int root_dir(bool create)
{
	char path[] = H2_ROOT;
	char *part, *save = NULL;
	int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);

	if (fd < 0)
		fail("open root");
	for (part = strtok_r(path, "/", &save); part;
	     part = strtok_r(NULL, "/", &save)) {
		int next;

		if (create && mkdirat(fd, part, 0700) && errno != EEXIST)
			fail("mkdir parent");
		next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (next < 0)
			fail("open parent");
		close(fd);
		fd = next;
	}
	return fd;
}

static double seconds(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		fail("clock_gettime");
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void verify(int dir, uint64_t seed, uint8_t *expected, uint8_t *actual)
{
	struct stat st;
	uint64_t offset;
	double start = seconds();
	int fd = openat(dir, "data.bin", O_RDONLY | O_DIRECT | O_NOFOLLOW | O_CLOEXEC);

	if (fd < 0)
		fail("open direct read");
	if (fstat(fd, &st))
		fail("stat data");
	if (!S_ISREG(st.st_mode) || st.st_size != TOTAL) {
		fprintf(stderr, "FAIL: expected a regular 64 MiB file\n");
		exit(EXIT_FAILURE);
	}
	for (offset = 0; offset < TOTAL; offset += CHUNK) {
		ssize_t n = pread(fd, actual, CHUNK, offset);

		if (n != CHUNK) {
			fprintf(stderr, "FAIL: direct read offset=%" PRIu64 " bytes=%zd errno=%d\n",
				offset, n, errno);
			exit(EXIT_FAILURE);
		}
		pattern(expected, seed, offset);
		if (memcmp(actual, expected, CHUNK)) {
			size_t i;

			for (i = 0; i < CHUNK && actual[i] == expected[i]; i++)
				;
			fprintf(stderr, "FAIL: mismatch offset=%" PRIu64 " expected=%02x actual=%02x\n",
				offset + i, expected[i], actual[i]);
			exit(EXIT_FAILURE);
		}
	}
	close(fd);
	printf("PASS direct-read bytes=%llu seed=%016" PRIx64 " elapsed=%.3f\n",
	       TOTAL, seed, seconds() - start);
}

int main(int argc, char **argv)
{
	uint8_t *expected, *actual;
	uint64_t seed, offset;
	int parent, dir, fd;
	bool create;
	FILE *meta;
	char magic[32], extra;
	unsigned long long size;

	if (argc != 3 || (strcmp(argv[1], "prepare") && strcmp(argv[1], "verify")) ||
	    !argv[2][0] || strlen(argv[2]) > 80 ||
	    strspn(argv[2], "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(argv[2])) {
		fprintf(stderr, "Usage: %s prepare|verify UNIQUE_RUN_ID\n", argv[0]);
		return EXIT_FAILURE;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	create = !strcmp(argv[1], "prepare");
	parent = root_dir(create);
	if (create) {
		if (mkdirat(parent, argv[2], 0700))
			fail("mkdir fresh run (never reuse a run ID)");
		if (fsync(parent))
			fail("fsync parent");
	}
	dir = openat(parent, argv[2], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dir < 0)
		fail("open run");
	close(parent);
	if (posix_memalign((void **)&expected, 4096, CHUNK) ||
	    posix_memalign((void **)&actual, 4096, CHUNK)) {
		fprintf(stderr, "FAIL: aligned buffer allocation\n");
		return EXIT_FAILURE;
	}
	if (create) {
		double start = seconds();
		char text[128];
		int len;

		if (getrandom(&seed, sizeof(seed), 0) != sizeof(seed))
			fail("random seed");
		fd = openat(dir, "data.tmp", O_WRONLY | O_CREAT | O_EXCL | O_DIRECT |
			    O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd < 0)
			fail("create direct write");
		for (offset = 0; offset < TOTAL; offset += CHUNK) {
			pattern(expected, seed, offset);
			if (pwrite(fd, expected, CHUNK, offset) != CHUNK)
				fail("direct write");
		}
		if (fsync(fd))
			fail("fsync data");
		if (close(fd))
			fail("close data");
		if (renameat(dir, "data.tmp", dir, "data.bin") || fsync(dir))
			fail("commit data");
		fd = openat(dir, "manifest.tmp", O_WRONLY | O_CREAT | O_EXCL |
			    O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd < 0)
			fail("create manifest");
		len = snprintf(text, sizeof(text), "y2q-h2-storage-v1 %llu %016" PRIx64 "\n",
			       TOTAL, seed);
		if (write(fd, text, len) != len || fsync(fd))
			fail("write manifest");
		if (close(fd))
			fail("close manifest");
		if (renameat(dir, "manifest.tmp", dir, "manifest.txt") || fsync(dir))
			fail("commit manifest");
		printf("PASS direct-write bytes=%llu seed=%016" PRIx64 " elapsed=%.3f\n",
		       TOTAL, seed, seconds() - start);
	} else {
		struct stat st;

		fd = openat(dir, "manifest.txt", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		if (fd < 0)
			fail("open manifest");
		if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > 128) {
			fprintf(stderr, "FAIL: invalid manifest type/size\n");
			return EXIT_FAILURE;
		}
		meta = fdopen(fd, "r");
		if (!meta)
			fail("fdopen manifest");
		if (fscanf(meta, "%31s %llu %16" SCNx64 " %c", magic, &size, &seed, &extra) != 3 ||
		    strcmp(magic, "y2q-h2-storage-v1") || size != TOTAL) {
			fprintf(stderr, "FAIL: malformed manifest\n");
			return EXIT_FAILURE;
		}
		fclose(meta);
	}
	verify(dir, seed, expected, actual);
	close(dir);
	free(actual);
	free(expected);
	printf("PASS run=%s root=%s (retain for next-boot verification)\n", argv[2], H2_ROOT);
	return EXIT_SUCCESS;
}

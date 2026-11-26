// SPDX-License-Identifier: GPL-2.0-only
/* Brief affinity and anonymous-memory check on every online CPU. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double seconds(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		exit(2);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int worker(int cpu)
{
	cpu_set_t set;
	const size_t count = 8 * 1024 * 1024 / sizeof(uint64_t);
	volatile uint64_t *memory = malloc(count * sizeof(*memory));
	uint64_t iteration = 0;
	double start = seconds();

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (!memory || sched_setaffinity(0, sizeof(set), &set)) {
		perror("affinity/allocation");
		return 2;
	}
	do {
		size_t i;

		for (i = 0; i < count; i++)
			memory[i] = ((uint64_t)cpu << 56) ^ (iteration << 24) ^ i;
		for (i = 0; i < count; i++) {
			uint64_t expected = ((uint64_t)cpu << 56) ^ (iteration << 24) ^ i;

			if (memory[i] != expected) {
				fprintf(stderr, "FAIL CPU %d iteration=%" PRIu64 " word=%zu\n",
					cpu, iteration, i);
				return 1;
			}
		}
		if (sched_getcpu() != cpu)
			return 1;
		iteration++;
	} while (seconds() - start < 3);
	free((void *)memory);
	printf("PASS CPU %d iterations=%" PRIu64 " bytes=8388608 elapsed=%.3f\n",
	       cpu, iteration, seconds() - start);
	return 0;
}

int main(void)
{
	cpu_set_t available;
	pid_t children[CPU_SETSIZE];
	int count = 0, cpu, failed = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (sched_getaffinity(0, sizeof(available), &available)) {
		perror("getaffinity");
		return 2;
	}
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		pid_t child;

		if (!CPU_ISSET(cpu, &available))
			continue;
		/* y2q has eight CPUs. Avoid running a host-wide stress test. */
		if (count == 8) {
			failed = 1;
			break;
		}
		child = fork();
		if (child == 0)
			_exit(worker(cpu));
		if (child < 0) {
			perror("fork");
			failed = 1;
			break;
		}
		children[count++] = child;
	}
	for (cpu = 0; cpu < count; cpu++) {
		int status;

		if (waitpid(children[cpu], &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
			failed = 1;
	}
	printf("%s CPU workers=%d\n", failed || !count ? "FAIL" : "PASS", count);
	return failed || !count;
}

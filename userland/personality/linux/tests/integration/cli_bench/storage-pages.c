// Build with musl-gcc -static -O2 -pthread. Run with --generate on the host,
// install stdout as /storage-pattern in the guest, then run without arguments.
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { chunk = 128 * 1024, workers = 12, blocks = workers * 32 };
static int fd;

static unsigned char pattern(uint32_t offset)
{
	uint32_t value = offset * 2654435761u;

	return (value ^ (value >> 13)) >> 24;
}

static void *verify(void *arg)
{
	unsigned char *data = malloc(chunk + 2);
	assert(data);
	for (unsigned i = (uintptr_t)arg; i < blocks; i += workers) {
		off_t offset = i * chunk;
		size_t length = i == blocks - 1 ? chunk - 37 : chunk;

		memset(data, 0x5a, chunk + 2);
		size_t done = 0;
		while (done < length) {
			ssize_t n = pread(fd, data + 1 + done, chunk - done, offset + done);

			if (n < 0)
				perror("pread");
			assert(n > 0 && (size_t)n <= length - done);
			done += n;
		}
		assert(data[0] == 0x5a && data[length + 1] == 0x5a);
		for (size_t j = 0; j < length; j++)
			assert(data[j + 1] == pattern(offset + j));
	}
	free(data);
	return NULL;
}

int main(int argc, char **argv)
{
	pthread_t threads[workers];

	if (argc == 2 && !strcmp(argv[1], "--generate")) {
		for (unsigned i = 0; i < blocks * chunk - 37; i++)
			putchar(pattern(i));
		return fflush(stdout) || ferror(stdout);
	}
	fd = open("/storage-pattern", O_RDONLY);
	assert(fd >= 0);
	for (uintptr_t i = 0; i < workers; i++)
		assert(!pthread_create(&threads[i], NULL, verify, (void *)i));
	for (unsigned i = 0; i < workers; i++)
		assert(!pthread_join(threads[i], NULL));
	close(fd);
	puts("storage pages passed");
}

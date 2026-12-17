// Unpack a D2SPK001 slim sparse CASC stream onto an ext4 destination directory,
// preserving sparse holes via ftruncate + pwrite and verifying the CRC32 trailer.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint32_t crc_tab[256];
static void crc_init(void) {
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
		crc_tab[i] = c;
	}
}
static uint32_t crc_update(uint32_t crc, const uint8_t *buf, size_t n) {
	uint32_t c = ~crc;
	for (size_t i = 0; i < n; i++) c = crc_tab[(c ^ buf[i]) & 0xffu] ^ (c >> 8);
	return ~c;
}

typedef struct {
	int *fds;
	int count;
	int cur;
} Stream;

static int read_exact(Stream *st, void *buf, size_t n) {
	uint8_t *p = buf;
	while (n > 0) {
		if (st->cur >= st->count) return -1;
		ssize_t r = read(st->fds[st->cur], p, n);
		if (r < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (r == 0) {
			st->cur++;
			continue;
		}
		p += r;
		n -= (size_t)r;
	}
	return 0;
}

static void mkdirs(const char *path) {
	char tmp[4096];
	snprintf(tmp, sizeof tmp, "%s", path);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0755);
			*p = '/';
		}
	}
}

int main(int argc, char **argv) {
	int update = 0;
	int argi = 1;
	if (argi < argc && strcmp(argv[argi], "-u") == 0) {
		update = 1;
		argi++;
	}
	if (argc - argi < 1) {
		fprintf(stderr, "usage: %s [-u] <dest_dir> [part1.spk ...]\n", argv[0]);
		return 2;
	}
	crc_init();
	const char *dest = argv[argi++];
	(void)mkdir(dest, 0755);

	int stdin_fd = STDIN_FILENO;
	int *fds = &stdin_fd;
	int nfds = 1;
	if (argi < argc) {
		nfds = argc - argi;
		fds = malloc((size_t)nfds * sizeof(int));
		if (!fds) return 1;
		for (int i = 0; i < nfds; i++) {
			fds[i] = open(argv[argi + i], O_RDONLY);
			if (fds[i] < 0) {
				fprintf(stderr, "open %s: %s\n", argv[argi + i], strerror(errno));
				return 1;
			}
		}
	}
	Stream st = {fds, nfds, 0};

	char magic[8];
	uint32_t file_count = 0;
	if (read_exact(&st, magic, 8) != 0 || memcmp(magic, "D2SPK001", 8) != 0 ||
		read_exact(&st, &file_count, 4) != 0) {
		fprintf(stderr, "bad header\n");
		return 1;
	}

	enum { BUF_SZ = 1024 * 1024 };
	uint8_t *buf = malloc(BUF_SZ);
	if (!buf) return 1;
	uint32_t crc = 0;
	uint64_t total_written = 0;

	for (uint32_t i = 0; i < file_count; i++) {
		uint16_t plen = 0;
		if (read_exact(&st, &plen, 2) != 0 || plen == 0 || plen >= 1024) {
			fprintf(stderr, "bad path len at file %u\n", i);
			return 1;
		}
		char rel[1024];
		if (read_exact(&st, rel, plen) != 0) return 1;
		rel[plen] = '\0';
		uint64_t lsize = 0;
		uint32_t ecnt = 0;
		if (read_exact(&st, &lsize, 8) != 0 || read_exact(&st, &ecnt, 4) != 0) return 1;

		char full[4096];
		snprintf(full, sizeof full, "%s/%s", dest, rel);
		mkdirs(full);
		int flags = O_CREAT | O_WRONLY | (update ? 0 : O_TRUNC);
		int fd = open(full, flags, 0644);
		if (fd < 0) {
			fprintf(stderr, "open %s: %s\n", full, strerror(errno));
			return 1;
		}
		struct stat fst;
		if (!update || fstat(fd, &fst) != 0 || (uint64_t)fst.st_size != lsize) {
			if (ftruncate(fd, (off_t)lsize) != 0) {
				fprintf(stderr, "ftruncate %s: %s\n", full, strerror(errno));
				close(fd);
				return 1;
			}
		}
		for (uint32_t e = 0; e < ecnt; e++) {
			uint64_t off = 0, len = 0;
			if (read_exact(&st, &off, 8) != 0 || read_exact(&st, &len, 8) != 0) return 1;
			uint64_t cur_off = off, rem = len;
			while (rem > 0) {
				size_t take = rem > BUF_SZ ? BUF_SZ : (size_t)rem;
				if (read_exact(&st, buf, take) != 0) {
					fprintf(stderr, "truncated extent in %s\n", rel);
					close(fd);
					return 1;
				}
				crc = crc_update(crc, buf, take);
				size_t done = 0;
				while (done < take) {
					ssize_t w = pwrite(fd, buf + done, take - done, (off_t)(cur_off + done));
					if (w < 0 && errno == EINTR) continue;
					if (w <= 0) {
						fprintf(stderr, "pwrite %s: %s\n", full, strerror(errno));
						close(fd);
						return 1;
					}
					done += (size_t)w;
				}
				cur_off += take;
				rem -= take;
				total_written += take;
			}
		}
		close(fd);
	}

	uint32_t want_crc = 0;
	char end_magic[8];
	if (read_exact(&st, &want_crc, 4) != 0 || read_exact(&st, end_magic, 8) != 0 ||
		memcmp(end_magic, "D2SPKEND", 8) != 0) {
		fprintf(stderr, "bad trailer\n");
		return 1;
	}
	if (crc != want_crc) {
		fprintf(stderr, "CRC32 mismatch: got 0x%08x want 0x%08x\n", crc, want_crc);
		return 1;
	}
	fprintf(stderr, "UNPACK_OK files=%u payload=%.1fMB crc32=0x%08x\n",
			file_count, (double)total_written / 1e6, crc);
	return 0;
}

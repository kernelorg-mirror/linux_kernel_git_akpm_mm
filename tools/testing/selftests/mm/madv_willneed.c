// SPDX-License-Identifier: GPL-2.0
/*
 * MADV_WILLNEED tests.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <unistd.h>

#include "kselftest_harness.h"
#include "vm_util.h"

/* Don't swap out a huge page which is bigger than this */
#define HUGE_MAX	(32UL << 20)
/* Small pages which follow the huge page in the file */
#define NR_TAIL		16

/* Returns the number which follows @key in a /proc file of "key value" lines */
static unsigned long read_proc(const char *path, const char *key)
{
	unsigned long val = 0;
	char line[128];
	FILE *f;

	f = fopen(path, "r");
	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, key, strlen(key)))
			continue;
		val = strtoul(line + strlen(key), NULL, 10);
		break;
	}
	fclose(f);
	return val;
}

/* Read @nr pages at @addr.  Returns the number of major faults which it took. */
static long major_faults_reading(char *addr, unsigned long nr)
{
	struct rusage before, after;

	getrusage(RUSAGE_SELF, &before);
	force_read_pages(addr, nr, psize());
	getrusage(RUSAGE_SELF, &after);
	return after.ru_majflt - before.ru_majflt;
}

/*
 * Map a new file on a tmpfs which is mounted with huge=always: one PMD-sized
 * folio and then NR_TAIL small pages.  Get it all swapped out and out of the
 * swap cache.  Skips the test and returns NULL if that cannot be done here.
 */
static char *tmpfs_swapped_out(struct __test_metadata *_metadata)
{
	unsigned long size = pmd_psize() + NR_TAIL * psize();
	unsigned char vec[HUGE_MAX / 4096 + NR_TAIL];
	char dir[] = "/tmp/madv_willneed-XXXXXX";
	unsigned long swpout, i, resident = 1;
	char *addr;
	int try, fd;

	if (!pmd_psize() || pmd_psize() > HUGE_MAX)
		SKIP(return NULL, "no PMD-sized huge pages, or they are too big");
	if (read_proc("/proc/meminfo", "SwapFree:") < size / 1024)
		SKIP(return NULL, "not enough free swap");
	if (!mkdtemp(dir) || mount("tmpfs", dir, "tmpfs", 0, "huge=always")) {
		rmdir(dir);
		SKIP(return NULL, "can't mount a tmpfs with huge=always");
	}
	fd = open(dir, O_TMPFILE | O_RDWR, 0600);
	umount2(dir, MNT_DETACH);
	rmdir(dir);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, ftruncate(fd, size));
	addr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, addr);
	close(fd);
	memset(addr, 1, size);

	/* MADV_PAGEOUT only starts the writes: wait up to one second */
	swpout = read_proc("/proc/vmstat", "thp_swpout ");
	for (try = 0; try < 100 && resident; try++) {
		if (try)
			usleep(10000);
		madvise(addr, size, MADV_PAGEOUT);
		ASSERT_EQ(0, mincore(addr, size, vec));
		for (i = 0, resident = 0; i < size / psize(); i++)
			resident += vec[i] & 1;
	}
	if (resident)
		SKIP(return NULL, "the pages stay in memory: is swap on zram?");
	if (read_proc("/proc/vmstat", "thp_swpout ") == swpout)
		SKIP(return NULL, "no PMD-sized folio was written to swap");

	return addr;
}

/*
 * A large tmpfs folio which was swapped out has one swap entry in the page
 * cache for all of its pages.  MADV_WILLNEED must read in every page of it,
 * so that none of them takes a major fault afterwards.
 */
TEST(tmpfs_huge_whole)
{
	unsigned long nr = pmd_psize() / psize() + NR_TAIL;
	char *addr = tmpfs_swapped_out(_metadata);

	if (!addr)
		return;
	ASSERT_EQ(0, madvise(addr, nr * psize(), MADV_WILLNEED));
	EXPECT_EQ(0, major_faults_reading(addr, nr));
}

/*
 * The same for a range which starts in the middle of the large folio.  The
 * small pages which follow the folio must not be skipped.
 */
TEST(tmpfs_huge_from_middle)
{
	unsigned long half = pmd_psize() / 2;
	char *addr = tmpfs_swapped_out(_metadata);

	if (!addr)
		return;
	ASSERT_EQ(0, madvise(addr + half, half + NR_TAIL * psize(),
			     MADV_WILLNEED));
	EXPECT_EQ(0, major_faults_reading(addr + 2 * half, NR_TAIL));
	EXPECT_EQ(0, major_faults_reading(addr + half, half / psize()));
}

TEST_HARNESS_MAIN

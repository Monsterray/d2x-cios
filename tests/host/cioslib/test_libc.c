/*
 * Host test of cios-lib's libc.c memcpy.
 *
 * libc.c is compiled here with its functions under other names (they would
 * replace the PC's own) and the 16-byte ldmia/stmia step (D2X_COPY16, ARM
 * assembly) replaced by a C copy of the same four words. The ARM instructions
 * themselves are not run here: the copy of them is exercised on the Wii by
 * every module that links it. This test covers the logic around them: the
 * alignment cases, the 16-byte / 4-byte / byte split of the length, the
 * return value, and the MEM1 rule (no byte stores: a byte is written by
 * read-modify-write of its word).
 *
 * The MEM1 mode (test_mem1_limit above the buffer) runs the byte tail as the
 * module does in MEM1. The RMW is written for a big-endian CPU: on this
 * little-endian PC it puts the byte at the mirrored place of its word
 * (3 - (addr & 3)). The expected image below models that exactly, so a copy
 * that stored a byte where the RMW would not, or touched a word it should not,
 * differs from it. Every byte around the destination is compared, not only
 * the copied ones.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define HOSTCHECK_MAIN
#include "hostcheck.h"

/* libc.c includes cios-lib's mem.h, which wants the Wii's types: its include guard is set here
 * so it is skipped, and MEM1_SIZE is a variable the tests set. */
uintptr_t test_mem1_limit;
#define _MEM_H_
#define MEM1_SIZE test_mem1_limit

#define D2X_COPY16(d, s) do { \
		unsigned int *d32 = (unsigned int *)(d), *s32 = (unsigned int *)(s); \
		unsigned int t0 = s32[0], t1 = s32[1], t2 = s32[2], t3 = s32[3]; \
		d32[0] = t0; d32[1] = t1; d32[2] = t2; d32[3] = t3; \
		(d) = (void *)((uintptr_t)(d) + 16); \
		(s) = (const void *)((uintptr_t)(s) + 16); \
	} while (0)

#define memset d2x_memset
#define memcpy d2x_memcpy
#define memcmp d2x_memcmp
#define strcmp d2x_strcmp
#define strncmp d2x_strncmp
#define strlen d2x_strlen
#define strnlen d2x_strnlen
#define strcat d2x_strcat
#define strchr d2x_strchr
#define strcpy d2x_strcpy
#define strncpy d2x_strncpy
#define srand d2x_srand
#define rand d2x_rand
#include "libc.c"
#undef memset
#undef memcpy
#undef memcmp
#undef strcmp
#undef strncmp
#undef strlen
#undef strnlen
#undef strcat
#undef strchr
#undef strcpy
#undef strncpy
#undef srand
#undef rand

#define MAXLEN 300
#define PAD 16
#define BUFSZ (PAD + 8 + MAXLEN + PAD + 8)

static uint8_t srcbuf[BUFSZ + 16] __attribute__((aligned(16)));
static uint8_t dstbuf[BUFSZ + 16] __attribute__((aligned(16)));
static uint8_t expbuf[BUFSZ + 16] __attribute__((aligned(16)));

static void fill(void)
{
	size_t i;

	for (i = 0; i < sizeof(srcbuf); i++) {
		srcbuf[i] = (uint8_t)(i * 7 + 1);
		dstbuf[i] = 0xA5;
		expbuf[i] = 0xA5;
	}
}

/* index of the byte that the RMW writes for address a (in the PC's memory) */
static size_t rmw_index(size_t a)
{
	return (a & ~(size_t)3) + (3 - (a & 3));
}

/* One copy, compared with its model. do/so: offsets of dest and src in their buffers. */
static void one(size_t doff, size_t soff, size_t len, int mem1)
{
	size_t i, words = 0;
	void *ret;

	fill();
	test_mem1_limit = mem1 ? UINTPTR_MAX : 0;
	ret = d2x_memcpy(dstbuf + PAD + doff, srcbuf + PAD + soff, len);
	CHECK(ret == dstbuf + PAD + doff, "doff %zu soff %zu len %zu mem1 %d: wrong return value",
	      doff, soff, len, mem1);

	/* the model: whole words when both are aligned, then bytes */
	if (((doff | soff) & 3) == 0)
		words = len & ~(size_t)3;
	for (i = 0; i < words; i++)
		expbuf[PAD + doff + i] = srcbuf[PAD + soff + i];
	for (i = words; i < len; i++) {
		size_t a = PAD + doff + i;

		if (mem1)
			a = rmw_index(a);
		expbuf[a] = srcbuf[PAD + soff + i];
	}

	for (i = 0; i < sizeof(dstbuf); i++)
		CHECK(dstbuf[i] == expbuf[i],
		      "doff %zu soff %zu len %zu mem1 %d: byte %zu is 0x%02x, want 0x%02x",
		      doff, soff, len, mem1, i, dstbuf[i], expbuf[i]);
}

static void test_all_alignments_and_lengths(void)
{
	size_t doff, soff, len;
	int mem1;

	/* the buffers are 16-aligned and PAD is 16, so doff/soff are the alignments */
	for (mem1 = 0; mem1 <= 1; mem1++)
		for (doff = 0; doff < 8; doff++)
			for (soff = 0; soff < 8; soff++)
				for (len = 0; len <= 70; len++) {
					one(doff, soff, len, mem1);
					CHECK_OK();
				}
}

static void test_long_lengths(void)
{
	static const size_t lens[] = { 79, 80, 81, 127, 128, 129, 255, 256, 257, 299, 300 };
	size_t doff, soff, i;
	int mem1;

	for (mem1 = 0; mem1 <= 1; mem1++)
		for (doff = 0; doff < 5; doff++)
			for (soff = 0; soff < 5; soff++)
				for (i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
					one(doff, soff, lens[i], mem1);
					CHECK_OK();
				}
}

/* Aligned MEM1 copies are whole words: the RMW must not run, so nothing is mirrored. */
static void test_aligned_mem1_is_word_copy(void)
{
	size_t len;

	for (len = 0; len <= 64; len += 4) {
		fill();
		test_mem1_limit = UINTPTR_MAX;
		d2x_memcpy(dstbuf + PAD, srcbuf + PAD, len);
		CHECK(memcmp(dstbuf + PAD, srcbuf + PAD, len) == 0, "len %zu: not a straight copy", len);
		CHECK(dstbuf[PAD + len] == 0xA5 && dstbuf[PAD - 1] == 0xA5, "len %zu: wrote outside", len);
	}
}

/* The byte loop picks MEM1 from the destination only: a copy to above MEM1 is plain bytes. */
static void test_dest_above_mem1_is_plain(void)
{
	size_t doff;

	for (doff = 0; doff < 4; doff++) {
		fill();
		test_mem1_limit = 0;
		d2x_memcpy(dstbuf + PAD + doff, srcbuf + PAD + 1, 7);
		CHECK(memcmp(dstbuf + PAD + doff, srcbuf + PAD + 1, 7) == 0, "doff %zu: not a straight copy", doff);
	}
}

static const struct hc_test tests[] = {
	{ "all-alignments-and-lengths", test_all_alignments_and_lengths, false },
	{ "long-lengths", test_long_lengths, false },
	{ "aligned-mem1-is-word-copy", test_aligned_mem1_is_word_copy, false },
	{ "dest-above-mem1-is-plain", test_dest_above_mem1_is_plain, false },
};

int main(int argc, char **argv)
{
	return hc_main(tests, HC_COUNT(tests), argc, argv, NULL);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test-bitmap-chunks.c - print_bitmap_chunks() must list exactly the
 * dirty chunks of a bitmap, folding runs into "first-last" ranges, in
 * the form md's bitmap_set_bits sysfs file accepts.
 */
#include "mdadm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* pr_err() and friends print this; mdadm.c normally defines it. */
const char Name[] = "test-bitmap-chunks";

static int failures;

static void set_chunk(unsigned char *bits, unsigned long long k)
{
	bits[k / 8] |= 1 << (k % 8);
}

static void check(const char *label, const unsigned char *bits,
		  unsigned long long nbits, const char *want)
{
	char *got = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&got, &len);

	if (!f) {
		printf("FAIL: %s (open_memstream)\n", label);
		failures++;
		return;
	}
	print_bitmap_chunks(f, bits, nbits);
	fclose(f);
	if (strcmp(got, want) == 0) {
		printf("  ok: %s\n", label);
	} else {
		printf("FAIL: %s (got \"%s\", want \"%s\")\n", label, got,
		       want);
		failures++;
	}
	free(got);
}

int main(void)
{
	/* more chunks than the first 8192-byte read of a bitmap holds */
	unsigned long long big = 70000;
	unsigned char *bits = calloc(1, (big + 7) / 8);
	unsigned long long k;

	if (!bits)
		return 2;

	check("no chunks", bits, 0, "");
	check("clean bitmap", bits, big, "");

	set_chunk(bits, 0);
	check("chunk 0", bits, 16, "0");

	set_chunk(bits, 3);
	set_chunk(bits, 7);
	set_chunk(bits, 8);
	set_chunk(bits, 9);
	check("single chunks and a range across a byte", bits, 16,
	      "0 3 7-9");

	set_chunk(bits, 15);
	check("last chunk, full byte", bits, 16, "0 3 7-9 15");
	check("bits past the last chunk are ignored", bits, 15, "0 3 7-9");
	check("range cut at the last chunk", bits, 9, "0 3 7-8");

	memset(bits, 0, (big + 7) / 8);
	set_chunk(bits, 12);
	check("last chunk in a partial byte", bits, 13, "12");

	memset(bits, 0xff, 2);
	check("every chunk dirty", bits, 13, "0-12");

	memset(bits, 0x55, 2);
	check("every second chunk dirty", bits, 16, "0 2 4 6 8 10 12 14");

	/* (8192 - 256) * 8 = 63488 bits fit in the first read */
	memset(bits, 0, (big + 7) / 8);
	set_chunk(bits, 63487);
	set_chunk(bits, 63488);
	set_chunk(bits, big - 1);
	check("range across the first read and the last chunk", bits, big,
	      "63487-63488 69999");

	memset(bits, 0, (big + 7) / 8);
	for (k = 65530; k < big; k++)
		set_chunk(bits, k);
	check("range up to the last chunk", bits, big, "65530-69999");

	free(bits);
	if (failures) {
		printf("%d check(s) failed\n", failures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}

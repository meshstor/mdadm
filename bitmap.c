/*
 * mdadm - manage Linux "md" devices aka RAID arrays.
 *
 * Copyright (C) 2004 Paul Clements, SteelEye Technology, Inc.
 *
 *    This program is free software; you can redistribute it and/or modify
 *    it under the terms of the GNU General Public License as published by
 *    the Free Software Foundation; either version 2 of the License, or
 *    (at your option) any later version.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    GNU General Public License for more details.
 *
 *    You should have received a copy of the GNU General Public License
 *    along with this program; if not, write to the Free Software
 *    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include "mdadm.h"
#include "xmalloc.h"

static inline void sb_le_to_cpu(bitmap_super_t *sb)
{
	sb->magic = __le32_to_cpu(sb->magic);
	sb->version = __le32_to_cpu(sb->version);
	/* uuid gets no translation */
	sb->events = __le64_to_cpu(sb->events);
	sb->events_cleared = __le64_to_cpu(sb->events_cleared);
	sb->state = __le32_to_cpu(sb->state);
	sb->chunksize = __le32_to_cpu(sb->chunksize);
	sb->daemon_sleep = __le32_to_cpu(sb->daemon_sleep);
	sb->sync_size = __le64_to_cpu(sb->sync_size);
	sb->write_behind = __le32_to_cpu(sb->write_behind);
	sb->nodes = __le32_to_cpu(sb->nodes);
	sb->sectors_reserved = __le32_to_cpu(sb->sectors_reserved);
}

static inline void sb_cpu_to_le(bitmap_super_t *sb)
{
	sb_le_to_cpu(sb); /* these are really the same thing */
}

mapping_t bitmap_states[] = {
	{ "OK", 0 },
	{ "Out of date", 2 },
	{ NULL, -1 }
};

static const char *bitmap_state(int state_num)
{
	char *state = map_num(bitmap_states, state_num);
	return state ? state : "Unknown";
}

static const char *human_chunksize(unsigned long bytes)
{
	static char buf[16];
	char *suffixes[] = { "B", "KB", "MB", "GB", "TB", NULL };
	int i = 0;

	while (bytes >> 10) {
		bytes >>= 10;
		i++;
	}

	snprintf(buf, sizeof(buf), "%lu %s", bytes, suffixes[i]);

	return buf;
}

/*
 * Lockless bitmap stores one byte per chunk, holding the chunk state,
 * starting 1024 bytes after the bitmap superblock.
 */
#define LLBITMAP_DATA_OFFSET 1024

static const char * const llbitmap_state_names[] = {
	"Unwritten", "Clean", "Dirty", "NeedSync", "Syncing",
	"NeedSyncUnwritten", "SyncingUnwritten", "CleanUnwritten",
};

#define LLBITMAP_NR_STATES ARRAY_SIZE(llbitmap_state_names)

typedef struct bitmap_info_s {
	bitmap_super_t sb;
	unsigned long long total_bits;
	unsigned long long dirty_bits;
	/* lockless bitmap only, last slot counts unknown states */
	unsigned long long llbitmap_states[LLBITMAP_NR_STATES + 1];
	/* strict read only: the bits, chunk k is bit k % 8 of byte k / 8 */
	unsigned char *bits;
} bitmap_info_t;

/* count the dirty bits in the first num_bits of byte */
static inline int count_dirty_bits_byte(char byte, int num_bits)
{
	int num = 0;

	switch (num_bits) { /* fall through... */
		case 8:	if (byte & 128) num++;
		case 7:	if (byte &  64) num++;
		case 6:	if (byte &  32) num++;
		case 5:	if (byte &  16) num++;
		case 4:	if (byte &   8) num++;
		case 3: if (byte &   4) num++;
		case 2:	if (byte &   2) num++;
		case 1:	if (byte &   1) num++;
		default: break;
	}

	return num;
}

static int count_dirty_bits(char *buf, int num_bits)
{
	int i, num = 0;

	for (i = 0; i < num_bits / 8; i++)
		num += count_dirty_bits_byte(buf[i], 8);

	if (num_bits % 8) /* not an even byte boundary */
		num += count_dirty_bits_byte(buf[i], num_bits % 8);

	return num;
}

static bool chunk_is_dirty(const unsigned char *bits, unsigned long long k)
{
	return bits[k / 8] & (1 << (k % 8));
}

/**
 * print_bitmap_chunks() - print the dirty chunks of a bitmap.
 * @f: stream to print to.
 * @bits: the bitmap, chunk k is bit k % 8 of byte k / 8.
 * @nbits: number of chunks.
 *
 * Prints decimal chunk numbers and ranges "first-last", separated by
 * single spaces, for example "0 3 7-12 40": the form that md's
 * bitmap_set_bits sysfs file accepts.  Prints nothing when no chunk
 * is dirty.
 */
void print_bitmap_chunks(FILE *f, const unsigned char *bits,
			 unsigned long long nbits)
{
	const char *sep = "";
	unsigned long long k, first;

	for (k = 0; k < nbits; k++) {
		if (!chunk_is_dirty(bits, k))
			continue;
		first = k;
		while (k + 1 < nbits && chunk_is_dirty(bits, k + 1))
			k++;
		if (first == k)
			fprintf(f, "%s%llu", sep, k);
		else
			fprintf(f, "%s%llu-%llu", sep, first, k);
		sep = " ";
	}
}

/**
 * llbitmap_count_states() - count lockless bitmap chunks per state.
 * @fd: bitmap fd, positioned after the first read.
 * @info: bitmap info, superblock already converted to CPU byte order.
 * @buf: 8192 byte aligned buffer holding the first read.
 * @n: number of bytes in @buf.
 *
 * Lockless bitmap chunksize is in sectors, not bytes.
 */
static void llbitmap_count_states(int fd, bitmap_info_t *info,
				  unsigned char *buf, ssize_t n)
{
	unsigned long long chunks, read_chunks = 0;
	ssize_t skip = LLBITMAP_DATA_OFFSET;

	chunks = (info->sb.sync_size + info->sb.chunksize - 1) /
		 info->sb.chunksize;

	/*
	 * The state array starts LLBITMAP_DATA_OFFSET bytes in. If the
	 * first read did not reach it, the file/device ends there; a
	 * further read() would resume at the wrong offset.
	 */
	if (n < LLBITMAP_DATA_OFFSET)
		goto out;

	while (read_chunks < chunks) {
		unsigned long long remaining = chunks - read_chunks;
		unsigned long long i;

		if (skip >= n) {
			n = read(fd, buf, 8192);
			if (n <= 0)
				break;
			skip = 0;
		}
		if (remaining > (unsigned long long)(n - skip))
			remaining = n - skip;

		for (i = 0; i < remaining; i++) {
			unsigned char state = buf[skip + i];

			if (state >= LLBITMAP_NR_STATES)
				state = LLBITMAP_NR_STATES;
			info->llbitmap_states[state]++;
		}

		read_chunks += remaining;
		skip = n;
	}
out:
	if (read_chunks < chunks)
		pr_err("WARNING: bitmap file is not large enough for array size %llu!\n\n",
			(unsigned long long)info->sb.sync_size);
	info->total_bits = read_chunks;
}

/*
 * bitmap_listable() - can the dirty chunks of @sb be listed exactly?
 * Only a classic little-endian bitmap of one node, in the state the
 * kernel writes for a valid bitmap and with plausible sizes, qualifies.
 * Prints the reason when it does not.
 */
static bool bitmap_listable(const bitmap_super_t *sb)
{
	if (sb->magic != BITMAP_MAGIC) {
		pr_err("invalid bitmap magic 0x%x\n", sb->magic);
		return false;
	}
	if (sb->version == BITMAP_MAJOR_LOCKLESS) {
		pr_err("cannot list the dirty chunks of a lockless bitmap\n");
		return false;
	}
	if (sb->version == BITMAP_MAJOR_CLUSTERED || sb->nodes) {
		pr_err("cannot list the dirty chunks of a clustered bitmap\n");
		return false;
	}
	if (sb->version != BITMAP_MAJOR_HI) {
		pr_err("cannot list the dirty chunks of bitmap version %u\n",
		       sb->version);
		return false;
	}
	if (sb->state & (1 << BITMAP_STALE)) {
		pr_err("bitmap is out of date, its bits are not valid\n");
		return false;
	}
	if (sb->state) {
		pr_err("unexpected bitmap state 0x%x\n", sb->state);
		return false;
	}
	if (sb->chunksize < 512 || (sb->chunksize & (sb->chunksize - 1))) {
		pr_err("invalid bitmap chunk size %u\n", sb->chunksize);
		return false;
	}
	if (sb->sync_size == 0 || sb->sync_size > UINT64_MAX / 512) {
		pr_err("invalid bitmap sync size %llu\n",
		       (unsigned long long)sb->sync_size);
		return false;
	}
	return true;
}

/**
 * bitmap_fd_read() - read a bitmap superblock and count its bits.
 * @fd: fd positioned at the bitmap superblock.
 * @brief: read the superblock only.
 * @strict: accept only a bitmap that bitmap_listable() accepts, keep
 *	its bits in info->bits, and fail where a bitmap that ends early
 *	would only print a warning.  @brief must be 0.
 */
static bitmap_info_t *bitmap_fd_read(int fd, int brief, bool strict)
{
	/* Note: fd might be open O_DIRECT, so we must be
	 * careful to align reads properly
	 */
	unsigned long long total_bits = 0, read_bits = 0, dirty_bits = 0;
	bitmap_info_t *info;
	void *buf;
	ssize_t n, skip;

	if (posix_memalign(&buf, 4096, 8192) != 0) {
		pr_err("failed to allocate 8192 bytes\n");
		return NULL;
	}
	n = read(fd, buf, 8192);
	if (n < (ssize_t)sizeof(bitmap_super_t)) {
		pr_err("failed to read superblock of bitmap file: %s\n",
		       n < 0 ? strerror(errno) : "file too short");
		free(buf);
		return NULL;
	}

	info = xcalloc(1, sizeof(*info));
	memcpy(&info->sb, buf, sizeof(info->sb));
	skip = sizeof(info->sb);

	sb_le_to_cpu(&info->sb); /* convert superblock to CPU byte ordering */

	if (strict && !bitmap_listable(&info->sb))
		goto fail;

	if (brief || info->sb.sync_size == 0 || info->sb.chunksize == 0)
		goto out;

	if (info->sb.version == BITMAP_MAJOR_LOCKLESS) {
		llbitmap_count_states(fd, info, buf, n);
		free(buf);
		return info;
	}

	/* read the rest of the file counting total bits and dirty bits --
	 * we stop when either:
	 * 1) we hit EOF, in which case we assume the rest of the bits (if any)
	 *    are dirty
	 * 2) we've read the full bitmap, in which case we ignore any trailing
	 *    data in the file
	 */
	total_bits = bitmap_bits(info->sb.sync_size, info->sb.chunksize);
	if (strict) {
		/* only a damaged sync size asks for this much */
		if (total_bits / 8 >= SIZE_MAX / 2) {
			pr_err("bitmap of %llu chunks is too large\n",
			       total_bits);
			goto fail;
		}
		info->bits = xcalloc(1, (total_bits + 7) / 8);
	}

	while(read_bits < total_bits) {
		unsigned long long remaining = total_bits - read_bits;

		if (n == 0) {
			n = read(fd, buf, 8192);
			skip = 0;
			if (n <= 0) {
				if (n < 0)
					pr_err("failed to read bitmap: %s\n",
					       strerror(errno));
				break;
			}
		}
		/* we want the full buffer */
		if (remaining > (unsigned long long)(n - skip) * 8)
			remaining = (n - skip) * 8;

		dirty_bits += count_dirty_bits(buf+skip, remaining);
		/* read_bits is a multiple of 8 until the last pass */
		if (info->bits)
			memcpy(info->bits + read_bits / 8, buf + skip,
			       (remaining + 7) / 8);

		read_bits += remaining;
		n = 0;
	}

	if (strict && read_bits < total_bits) {
		pr_err("bitmap ends after %llu of %llu chunks\n",
		       read_bits, total_bits);
		goto fail;
	}
	if (read_bits < total_bits) { /* file truncated... */
		pr_err("WARNING: bitmap file is not large enough for array size %llu!\n\n",
			(unsigned long long)info->sb.sync_size);
		total_bits = read_bits;
	}
out:
	free(buf);
	info->total_bits = total_bits;
	info->dirty_bits = dirty_bits;
	return info;
fail:
	free(buf);
	free(info->bits);
	free(info);
	return NULL;
}

static int
bitmap_file_open(char *filename, struct supertype **stp, int node_num, int fd)
{
	struct stat stb;
	struct supertype *st = *stp;

	/* won't re-open filename when (fd >= 0) */
	if (fd < 0)
		fd = open(filename, O_RDONLY|O_DIRECT);
	if (fd < 0) {
		pr_err("failed to open bitmap file %s: %s\n",
		       filename, strerror(errno));
		return -1;
	}

	if (fstat(fd, &stb) < 0) {
		pr_err("fstat failed for %s: %s\n", filename, strerror(errno));
		close(fd);
		return -1;
	}

	if ((stb.st_mode & S_IFMT) != S_IFBLK) {
		pr_err("bitmap file is not supported %s\n", filename);
		close(fd);
		return -1;
	}

	if (!st)
		st = guess_super(fd);

	if (!st) {
		/* just look at device... */
		lseek(fd, 0, 0);
	} else if (!st->ss->locate_bitmap) {
		pr_err("No bitmap possible with %s metadata\n", st->ss->name);
		close(fd);
		return -1;
	} else if (st->ss->locate_bitmap(st, fd, node_num)) {
		pr_err("%s doesn't have bitmap\n", filename);
		close(fd);
		fd = -1;
	}

	*stp = st;
	return fd;
}

static __u32 swapl(__u32 l)
{
	char *c = (char*)&l;
	char t= c[0];
	c[0] = c[3];
	c[3] = t;

	t = c[1];
	c[1] = c[2];
	c[2] = t;
	return l;
}

/*
 * export_bitmap() - print the bitmap of a member with a 1.x superblock
 * as KEY=value lines, ending with the list of dirty chunks.  Prints
 * nothing on stdout unless the list is complete.
 */
static int export_bitmap(char *filename, int fd, struct supertype *st)
{
	struct mdinfo mdi;
	bitmap_info_t *info;
	bitmap_super_t *sb;
	int no_bitmap, i;

	if (!st || st->ss != &super1) {
		pr_err("%s has no 1.x superblock\n", filename);
		return 1;
	}
	/*
	 * Load the superblock for its events.  That moves the file offset,
	 * so locate the bitmap again.
	 */
	if (st->ss->load_super(st, fd, NULL)) {
		pr_err("cannot load the superblock of %s\n", filename);
		return 1;
	}
	st->ss->getinfo_super(st, &mdi, NULL);
	no_bitmap = st->ss->locate_bitmap(st, fd, 0);
	st->ss->free_super(st);
	if (no_bitmap) {
		pr_err("%s doesn't have bitmap\n", filename);
		return 1;
	}

	info = bitmap_fd_read(fd, 0, true);
	if (!info)
		return 1;
	sb = &info->sb;
	/* the kernel treats such a bitmap as out of date */
	if (sb->events < mdi.events) {
		pr_err("bitmap events %llu are behind the superblock's %llu\n",
		       (unsigned long long)sb->events, mdi.events);
		free(info->bits);
		free(info);
		return 1;
	}

	/* bytes in on-disk order, as MD_UUID of --examine --export */
	printf("MD_BITMAP_UUID=");
	for (i = 0; i < 16; i++)
		printf("%s%02x", i && !(i % 4) ? ":" : "", sb->uuid[i]);
	printf("\n");
	printf("MD_BITMAP_EVENTS=%llu\n", (unsigned long long)sb->events);
	printf("MD_BITMAP_EVENTS_CLEARED=%llu\n",
	       (unsigned long long)sb->events_cleared);
	printf("MD_BITMAP_CHUNK_BYTES=%u\n", sb->chunksize);
	printf("MD_BITMAP_SYNC_SECTORS=%llu\n",
	       (unsigned long long)sb->sync_size);
	printf("MD_BITMAP_CHUNK_COUNT=%llu\n", info->total_bits);
	printf("MD_BITMAP_DIRTY_COUNT=%llu\n", info->dirty_bits);
	printf("MD_BITMAP_DIRTY_CHUNKS='");
	print_bitmap_chunks(stdout, info->bits, info->total_bits);
	printf("'\n");

	free(info->bits);
	free(info);
	if (fflush(stdout) != 0 || ferror(stdout)) {
		pr_err("failed to write the list of dirty chunks\n");
		return 1;
	}
	return 0;
}

int ExamineBitmap(char *filename, int brief, int export, int force,
		  struct supertype *st)
{
	/*
	 * Read the bitmap file and display its contents
	 */

	bitmap_super_t *sb;
	bitmap_info_t *info;
	int rv = 1;
	char buf[64];
	int swap;
	int fd = -1, i;
	__u32 uuid32[4];

	if (export && !force) {
		/*
		 * md changes the bits of a device that an array holds.
		 * --force reads such a device anyway, to check what a write
		 * to the array's bitmap_set_bits set.
		 */
		fd = open(filename, O_RDONLY | O_DIRECT | O_EXCL);
		if (fd < 0) {
			pr_err("cannot open %s exclusively: %s\n", filename,
			       strerror(errno));
			return rv;
		}
	}
	fd = bitmap_file_open(filename, &st, 0, fd);
	if (fd < 0)
		return rv;

	if (export) {
		rv = export_bitmap(filename, fd, st);
		close(fd);
		return rv;
	}

	info = bitmap_fd_read(fd, brief, false);
	if (!info) {
		close_fd(&fd);
		free(info);
		return rv;
	}
	sb = &info->sb;
	if (sb->magic != BITMAP_MAGIC) {
		pr_err("This is an md array.  To view a bitmap you need to examine\n");
		pr_err("a member device, not the array.\n");
		pr_err("Reporting bitmap that would be used if this array were used\n");
		pr_err("as a member of some other array\n");
	}
	printf("        Filename : %s\n", filename);
	printf("           Magic : %08x\n", sb->magic);
	if (sb->magic != BITMAP_MAGIC) {
		pr_err("invalid bitmap magic 0x%x, the bitmap file appears\n",
		       sb->magic);
		pr_err("to be corrupted or missing.\n");
	}
	printf("         Version : %d\n", sb->version);
	if (sb->version < BITMAP_MAJOR_LO ||
	    sb->version > BITMAP_MAJOR_LOCKLESS) {
		pr_err("unknown bitmap version %d, either the bitmap file\n",
		       sb->version);
		pr_err("is corrupted or you need to upgrade your tools\n");
		goto free_info;
	}

	rv = 0;
	if (st)
		swap = st->ss->swapuuid;
	else
#if __BYTE_ORDER == BIG_ENDIAN
		swap = 0;
#else
		swap = 1;
#endif
	memcpy(uuid32, sb->uuid, 16);
	if (swap)
		printf("            UUID : %08x:%08x:%08x:%08x\n",
		       swapl(uuid32[0]),
		       swapl(uuid32[1]),
		       swapl(uuid32[2]),
		       swapl(uuid32[3]));
	else
		printf("            UUID : %08x:%08x:%08x:%08x\n",
		       uuid32[0],
		       uuid32[1],
		       uuid32[2],
		       uuid32[3]);

	if (sb->nodes == 0) {
		printf("          Events : %llu\n", (unsigned long long)sb->events);
		printf("  Events Cleared : %llu\n", (unsigned long long)sb->events_cleared);
		printf("           State : %s\n", bitmap_state(sb->state));

	}

	if (sb->version == BITMAP_MAJOR_LOCKLESS)
		printf("       Chunksize : %s\n",
		       human_chunksize((unsigned long)sb->chunksize << 9));
	else
		printf("       Chunksize : %s\n", human_chunksize(sb->chunksize));
	printf("          Daemon : %ds flush period\n", sb->daemon_sleep);
	if (sb->write_behind)
		sprintf(buf, "Allow write behind, max %d", sb->write_behind);
	else
		sprintf(buf, "Normal");
	printf("      Write Mode : %s\n", buf);
	printf("       Sync Size : %llu%s\n", (unsigned long long)sb->sync_size/2,
					human_size(sb->sync_size * 512));

	if (sb->version == BITMAP_MAJOR_LOCKLESS) {
		const char *sep = " (";

		if (brief)
			goto free_info;
		printf("          Bitmap : %llu chunks", info->total_bits);
		for (i = 0; i <= (int)LLBITMAP_NR_STATES; i++) {
			if (!info->llbitmap_states[i])
				continue;
			printf("%s%s %llu", sep,
			       i < (int)LLBITMAP_NR_STATES ?
			       llbitmap_state_names[i] : "Unknown",
			       info->llbitmap_states[i]);
			sep = ", ";
		}
		printf("%s\n", info->total_bits ? ")" : "");
	} else if (sb->nodes == 0) {
		if (brief)
			goto free_info;
		printf("          Bitmap : %llu bits (chunks), %llu dirty (%2.1f%%)\n",
		       info->total_bits, info->dirty_bits,
		       100.0 * info->dirty_bits / (info->total_bits?:1));
	} else {
		printf("   Cluster nodes : %d\n", sb->nodes);
		printf("    Cluster name : %-64s\n", sb->cluster_name);
		for (i = 0; i < (int)sb->nodes; i++) {
			st = NULL;
			fd = bitmap_file_open(filename, &st, i, fd);
			if (fd < 0) {
				printf("   Unable to open bitmap file on node: %i\n", i);
				continue;
			}
			info = bitmap_fd_read(fd, brief, false);
			if (!info) {
				printf("   Unable to read bitmap on node: %i\n", i);
				continue;
			}
			free(sb);
			sb = &info->sb;
			if (sb->magic != BITMAP_MAGIC)
				pr_err("invalid bitmap magic 0x%x, the bitmap file appears to be corrupted\n", sb->magic);

			printf("       Node Slot : %d\n", i);
			printf("          Events : %llu\n",
			       (unsigned long long)sb->events);
			printf("  Events Cleared : %llu\n",
			       (unsigned long long)sb->events_cleared);
			printf("           State : %s\n", bitmap_state(sb->state));
			if (brief)
				continue;
			printf("          Bitmap : %llu bits (chunks), %llu dirty (%2.1f%%)\n",
			       info->total_bits, info->dirty_bits,
			       100.0 * info->dirty_bits / (info->total_bits?:1));
		}
	}

free_info:
	close(fd);
	free(info);
	return rv;
}

int IsBitmapDirty(char *filename)
{
	/*
	 * Read the bitmap file
	 * It will break reading bitmap action immediately when meeting any error.
	 *
	 * Return: 1(dirty), 0 (clean), -1(error)
	 */

	int fd = -1, rv = 0, i;
	struct supertype *st = NULL;
	bitmap_info_t *info = NULL;
	bitmap_super_t *sb = NULL;

	fd = bitmap_file_open(filename, &st, 0, fd);
	free(st);
	if (fd < 0)
		goto out;

	info = bitmap_fd_read(fd, 0, false);
	if (!info) {
		close(fd);
		goto out;
	}

	sb = &info->sb;
	for (i = 0; i < (int)sb->nodes; i++) {
		st = NULL;
		free(info);
		info = NULL;

		fd = bitmap_file_open(filename, &st, i, fd);
		free(st);
		if (fd < 0)
			goto out;

		info = bitmap_fd_read(fd, 0, false);
		if (!info) {
			close(fd);
			goto out;
		}

		sb = &info->sb;
		if (sb->magic != BITMAP_MAGIC) { /* invalid bitmap magic */
			free(info);
			close(fd);
			goto out;
		}

		if (info->dirty_bits)
			rv = 1;
	}
	close(fd);
	free(info);
	return rv;
out:
	return -1;
}

int CreateBitmap(char *filename, int force, char uuid[16],
		 unsigned long chunksize, unsigned long daemon_sleep,
		 unsigned long write_behind,
		 unsigned long long array_size /* sectors */,
		 int major)
{
	/*
	 * Create a bitmap file with a superblock and (optionally) a full bitmap
	 */

	FILE *fp;
	int rv = 1;
	char block[512];
	bitmap_super_t sb;
	long long bytes, filesize;

	if (!force && access(filename, F_OK) == 0) {
		pr_err("bitmap file %s already exists, use --force to overwrite\n", filename);
		return rv;
	}

	fp = fopen(filename, "w");
	if (fp == NULL) {
		pr_err("failed to open bitmap file %s: %s\n",
			filename, strerror(errno));
		return rv;
	}

	if (chunksize == UnSet) {
		/* We don't want more than 2^21 chunks, as 2^11 fill up one
		 * 4K page (2 bytes per chunk), and 2^10 address of those
		 * fill up a 4K indexing page.  2^20 might be safer, especially
		 * on 64bit hosts, so use that.
		 */
		chunksize = DEFAULT_BITMAP_CHUNK;
		/* <<20 for 2^20 chunks, >>9 to convert bytes to sectors */
		while (array_size > ((unsigned long long)chunksize << (20-9)))
			chunksize <<= 1;
	}

	memset(&sb, 0, sizeof(sb));
	sb.magic = BITMAP_MAGIC;
	sb.version = major;
	if (uuid != NULL)
		memcpy(sb.uuid, uuid, 16);
	sb.chunksize = chunksize;
	sb.daemon_sleep = daemon_sleep;
	sb.write_behind = write_behind;
	sb.sync_size = array_size;

	sb_cpu_to_le(&sb); /* convert to on-disk byte ordering */

	if (fwrite(&sb, sizeof(sb), 1, fp) != 1) {
		pr_err("failed to write superblock to bitmap file %s: %s\n", filename, strerror(errno));
		goto out;
	}

	/* calculate the size of the bitmap and write it to disk */
	bytes = (bitmap_bits(array_size, chunksize) + 7) / 8;
	if (!bytes) {
		rv = 0;
		goto out;
	}

	filesize = bytes + sizeof(sb);

	memset(block, 0xff, sizeof(block));

	while (bytes > 0) {
		if (fwrite(block, sizeof(block), 1, fp) != 1) {
			pr_err("failed to write bitmap file %s: %s\n", filename, strerror(errno));
			goto out;
		}
		bytes -= sizeof(block);
	}

	rv = 0;
	fflush(fp);
	/* make the file be the right size (well, to the nearest byte) */
	if (ftruncate(fileno(fp), filesize))
		perror("ftrunace");
out:
	fclose(fp);
	if (rv)
		unlink(filename); /* possibly corrupted, better get rid of it */
	return rv;
}

int bitmap_update_uuid(int fd, int *uuid, int swap)
{
	struct bitmap_super_s bm;
	if (lseek(fd, 0, 0) != 0)
		return 1;
	if (read(fd, &bm, sizeof(bm)) != sizeof(bm))
		return 1;
	if (bm.magic != __cpu_to_le32(BITMAP_MAGIC))
		return 1;
	copy_uuid(bm.uuid, uuid, swap);
	if (lseek(fd, 0, 0) != 0)
		return 2;
	if (write(fd, &bm, sizeof(bm)) != sizeof(bm)) {
		lseek(fd, 0, 0);
		return 2;
	}
	lseek(fd, 0, 0);
	return 0;
}

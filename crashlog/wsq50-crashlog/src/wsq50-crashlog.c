// SPDX-License-Identifier: GPL-2.0
/*
 * Keep the last kernel log in plain RAM so that it can be found after a reboot.
 *
 * Nothing is reserved: the module owns a few blocks spread over memory and
 * writes self-checking pages into them. Loaded again after a warm reset, it
 * searches all of RAM for such pages and shows them in /proc/crashlog.
 */
#include <linux/atomic.h>
#include <linux/crc32.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kdebug.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/proc_fs.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <asm/cacheflush.h>

#define REC_MAGIC1	0x57535135
#define REC_MAGIC2	0x30c4a5e7
#define REC_DATA	(PAGE_SIZE - sizeof(struct rec_hdr))
#define LOG_PARTS	15
#define LOG_MAX		(LOG_PARTS * REC_DATA)
#define OUT_MAX		(2 * LOG_MAX + 4096)
#define BLOCK_ORDER	5	/* 1 alive page + 2 logs, 31 of 32 pages used */
#define CHUNK_ORDER	10	/* the copies start in different 4 MiB chunks */
#define COPIES		8

enum { KIND_ALIVE = 1, KIND_LOG1 = 2, KIND_LOG2 = 3 };

struct rec_hdr {
	u32 magic1, magic2;
	u32 id;		/* wall clock seconds when the module was loaded */
	u32 seq;	/* counts up on every write */
	u32 kind;
	u32 part, parts;
	u32 len;	/* bytes of data in this page */
	u32 crc;	/* over the header with crc = 0, then the data */
};

static u32 rec_crc(const struct rec_hdr *h, const void *data)
{
	struct rec_hdr tmp = *h;

	tmp.crc = 0;
	return crc32_le(crc32_le(~0, &tmp, sizeof(tmp)), data, h->len);
}

static void rec_write(void *page, u32 id, u32 seq, u32 kind, u32 part,
		      u32 parts, const char *data, u32 len)
{
	struct rec_hdr hdr;
	char *dst = page + sizeof(struct rec_hdr);

	if (len > REC_DATA)
		len = REC_DATA;

	((struct rec_hdr *)page)->magic1 = 0;
	barrier();

	memcpy(dst, data, len);

	hdr.magic1 = REC_MAGIC1;
	hdr.magic2 = REC_MAGIC2;
	hdr.id = id;
	hdr.seq = seq;
	hdr.kind = kind;
	hdr.part = part;
	hdr.parts = parts;
	hdr.len = len;
	hdr.crc = rec_crc(&hdr, dst);

	memcpy(page, &hdr, sizeof(hdr));
	__cpuc_flush_dcache_area(page, sizeof(struct rec_hdr) + len);
}

static bool rec_valid(const void *page)
{
	const struct rec_hdr *h = page;

	if (h->magic1 != REC_MAGIC1 || h->magic2 != REC_MAGIC2)
		return false;
	if (h->kind < KIND_ALIVE || h->kind > KIND_LOG2)
		return false;
	if (h->parts < 1 || h->parts > LOG_PARTS)
		return false;
	if (h->part >= h->parts)
		return false;
	if (h->len > REC_DATA)
		return false;

	return rec_crc(h, page + sizeof(struct rec_hdr)) == h->crc;
}

static u32 found_id, found_parts[3], found_have[3],
	found_len[3][LOG_PARTS], found_seq[3][LOG_PARTS];
static char *found_text[3];

static void found_add(const void *page, u32 own_id)
{
	const struct rec_hdr *h = page;
	u32 k = h->kind - KIND_ALIVE;
	u32 mask = 1U << h->part;
	u32 i;

	if (h->id == own_id)
		return;
	if (h->id < found_id)
		return;
	if (h->id > found_id) {
		found_id = h->id;
		for (i = 0; i < 3; i++) {
			found_parts[i] = 0;
			found_have[i] = 0;
		}
	}

	if ((found_have[k] & mask) && found_seq[k][h->part] >= h->seq)
		return;

	memcpy(found_text[k] + h->part * REC_DATA,
	       (const char *)page + sizeof(struct rec_hdr), h->len);
	found_len[k][h->part] = h->len;
	found_seq[k][h->part] = h->seq;
	found_have[k] |= mask;
	found_parts[k] = h->parts;
}

static size_t found_format(char *out, size_t size)
{
	static const char *const titles[3] = {
		"== alive ==\n",
		"== log 1 (first dump) ==\n",
		"== log 2 (last dump) ==\n"
	};
	size_t n = 0, room, c, m;
	int i, part;

	if (found_id == 0)
		return scnprintf(out, size, "no earlier record found\n");

	n = scnprintf(out, size, "record id %u\n", found_id);

	for (i = 0; i < 3; i++) {
		if (!found_have[i])
			continue;

		room = size > n ? size - n : 0;
		n += scnprintf(out + n, room, "%s", titles[i]);

		for (part = 0; part < (int)found_parts[i]; part++) {
			room = size > n ? size - n : 0;
			if (found_have[i] & (1U << part)) {
				c = min_t(size_t, found_len[i][part], room);
				if (c)
					memcpy(out + n,
					       found_text[i] + part * REC_DATA,
					       c);
				n += c;
			} else {
				n += scnprintf(out + n, room,
					       "\n[part %u missing]\n", part);
			}
		}

		room = size > n ? size - n : 0;
		n += scnprintf(out + n, room, "\n");
	}

	return n;
}

static void probe_line(int reg, unsigned long val)
{
	unsigned long line;
	u32 a[16], b[16], c[16];
	const char *state;
	int r;

	if (!virt_addr_valid((void *)val))
		return;

	line = val & ~63UL;

	r = copy_from_kernel_nofault(a, (void *)line, 64);
	if (r) {
		pr_emerg("probe: r%d=%08lx unreadable\n", reg, val);
		return;
	}

	r = copy_from_kernel_nofault(b, (void *)line, 64);
	if (r) {
		pr_emerg("probe: r%d=%08lx unreadable\n", reg, val);
		return;
	}

	/* Write back, then drop the line, so that c comes from memory */
	__cpuc_flush_dcache_area((void *)line, 64);

	r = copy_from_kernel_nofault(c, (void *)line, 64);
	if (r) {
		pr_emerg("probe: r%d=%08lx unreadable\n", reg, val);
		return;
	}

	if (memcmp(a, b, 64))
		state = "CHANGING";
	else if (memcmp(b, c, 64))
		state = "CACHE-ONLY";
	else
		state = "SAME";

	pr_emerg("probe: r%d=%08lx line=%08lx %s\n", reg, val, line, state);
	print_hex_dump(KERN_EMERG, "probe:  ", DUMP_PREFIX_OFFSET, 16, 4, b, 64, false);
	if (!strcmp(state, "CACHE-ONLY"))
		print_hex_dump(KERN_EMERG, "probe:  ", DUMP_PREFIX_OFFSET, 16, 4, c, 64, false);

}

static int probe_die(struct notifier_block *nb, unsigned long action, void *data)
{
	struct die_args *args = data;
	struct pt_regs *regs;
	unsigned long seen[15];
	static atomic_t done = ATOMIC_INIT(0);
	int dup, i, j;

	if (action != DIE_OOPS || !args)
		return NOTIFY_DONE;

	regs = args->regs;
	if (!regs || user_mode(regs))
		return NOTIFY_DONE;

	if (atomic_xchg(&done, 1))
		return NOTIFY_DONE;

	for (i = 0; i < 15; i++) {
		if (i == 13) {		/* sp, already dumped by __die() */
			seen[i] = 0;
			continue;
		}

		seen[i] = regs->uregs[i] & ~63UL;

		dup = 0;
		for (j = 0; j < i; j++)
			if (j != 13 && seen[j] == seen[i]) {
				dup = 1;
				break;
			}

		if (!dup)
			probe_line(i, regs->uregs[i]);
	}

	return NOTIFY_DONE;
}

static struct notifier_block probe_die_nb = {
	.notifier_call = probe_die,
};

static unsigned long blocks[COPIES];
static int nblocks;
static u32 my_id;
static atomic_t my_seq;
static atomic_t dumps;
static char *logbuf[2];
static char *out;
static size_t out_len;
static struct timer_list alive_timer;
static struct proc_dir_entry *proc_entry;

static void save_all(u32 kind, u32 first_page, const char *text, u32 len)
{
	u32 seq, parts, part;
	int b;

	if (len > LOG_MAX)
		len = LOG_MAX;

	parts = DIV_ROUND_UP(len, REC_DATA);
	if (!parts)
		parts = 1;

	seq = (u32)atomic_inc_return(&my_seq);

	for (b = 0; b < nblocks; b++) {
		for (part = 0; part < parts; part++) {
			u32 off = part * REC_DATA;
			u32 n = len > off ? len - off : 0;

			if (n > REC_DATA)
				n = REC_DATA;

			rec_write((void *)(blocks[b] + (first_page + part) * PAGE_SIZE),
				  my_id, seq, kind, part, parts, text + off, n);
		}
	}
}

static void alive_tick(struct timer_list *t)
{
	char text[96];
	u32 len;

	len = scnprintf(text, sizeof(text), "alive up=%llu real=%llu\n",
			(unsigned long long)ktime_get_boottime_seconds(),
			(unsigned long long)ktime_get_real_seconds());

	save_all(KIND_ALIVE, 0, text, len);

	mod_timer(&alive_timer, jiffies + HZ);
}

static void crash_dump(struct kmsg_dumper *dumper, struct kmsg_dump_detail *detail)
{
	struct kmsg_dump_iter iter;
	char *buf;
	unsigned long kind, first_page;
	u32 n;
	size_t len = 0;

	n = (u32)atomic_inc_return(&dumps);
	if (n > 2)
		return;

	if (n == 1) {
		buf = logbuf[0];
		kind = KIND_LOG1;
		first_page = 1;
	} else {
		buf = logbuf[1];
		kind = KIND_LOG2;
		first_page = 1 + LOG_PARTS;
	}

	kmsg_dump_rewind(&iter);
	if (!kmsg_dump_get_buffer(&iter, false, buf, LOG_MAX, &len) || len == 0)
		return;

	save_all((u32)kind, (u32)first_page, buf, (u32)len);
}

static struct kmsg_dumper crash_dumper = {
	.dump = crash_dump,
	.max_reason = KMSG_DUMP_OOPS,
};

static int scan_ram(void)
{
	void *buf;
	unsigned long addr, end, pages = 0;

	buf = vmalloc(PAGE_SIZE);
	if (!buf)
		return -ENOMEM;

	end = (unsigned long)high_memory;
	for (addr = PAGE_OFFSET; addr < end; addr += PAGE_SIZE) {
		u32 m[2];

		pages++;
		if ((pages & 1023) == 0)
			cond_resched();

		if (!virt_addr_valid((void *)addr))
			continue;

		if (copy_from_kernel_nofault(m, (void *)addr, 8))
			continue;
		if (m[0] != REC_MAGIC1 || m[1] != REC_MAGIC2)
			continue;

		if (copy_from_kernel_nofault(buf, (void *)addr, PAGE_SIZE))
			continue;

		if (rec_valid(buf))
			found_add(buf, my_id);
	}

	vfree(buf);
	return 0;
}

static void alloc_blocks(void)
{
	gfp_t flags = GFP_KERNEL | __GFP_NOWARN | __GFP_NORETRY;
	int i, b;

	for (i = 0; i < COPIES; i++) {
		unsigned long addr = __get_free_pages(flags, CHUNK_ORDER);

		if (!addr)
			break;
		blocks[nblocks++] = addr;
	}

	for (b = 0; b < nblocks; b++) {
		unsigned long i;

		split_page(virt_to_page((void *)blocks[b]), CHUNK_ORDER);
		for (i = 1UL << BLOCK_ORDER; i < 1UL << CHUNK_ORDER; i++)
			free_page(blocks[b] + i * PAGE_SIZE);
		memset((void *)blocks[b], 0, PAGE_SIZE << BLOCK_ORDER);
	}
}

static void free_all(void)
{
	int b;

	for (b = 0; b < nblocks; b++) {
		unsigned long i;

		memset((void *)blocks[b], 0, PAGE_SIZE << BLOCK_ORDER);
		__cpuc_flush_dcache_area((void *)blocks[b], PAGE_SIZE << BLOCK_ORDER);
		for (i = 0; i < 1UL << BLOCK_ORDER; i++)
			free_page(blocks[b] + i * PAGE_SIZE);
	}
	nblocks = 0;

	vfree(logbuf[0]);
	vfree(logbuf[1]);
	vfree(found_text[0]);
	vfree(found_text[1]);
	vfree(found_text[2]);
	vfree(out);
}

static int crashlog_show(struct seq_file *m, void *v)
{
	seq_write(m, out, out_len);
	return 0;
}

static int __init crashlog_init(void)
{
	int ret;

	my_id = (u32)ktime_get_real_seconds();

	logbuf[0] = vzalloc(LOG_MAX);
	if (!logbuf[0]) {
		free_all();
		return -ENOMEM;
	}
	logbuf[1] = vzalloc(LOG_MAX);
	if (!logbuf[1]) {
		free_all();
		return -ENOMEM;
	}

	found_text[0] = vzalloc(LOG_MAX);
	if (!found_text[0]) {
		free_all();
		return -ENOMEM;
	}
	found_text[1] = vzalloc(LOG_MAX);
	if (!found_text[1]) {
		free_all();
		return -ENOMEM;
	}
	found_text[2] = vzalloc(LOG_MAX);
	if (!found_text[2]) {
		free_all();
		return -ENOMEM;
	}

	out = vzalloc(OUT_MAX);
	if (!out) {
		free_all();
		return -ENOMEM;
	}

	ret = scan_ram();
	if (ret) {
		free_all();
		return ret;
	}

	out_len = found_format(out, OUT_MAX);

	alloc_blocks();
	if (nblocks < 2) {
		free_all();
		return -ENOMEM;
	}

	proc_entry = proc_create_single("crashlog", 0400, NULL, crashlog_show);
	if (!proc_entry) {
		free_all();
		return -ENOMEM;
	}

	ret = kmsg_dump_register(&crash_dumper);
	if (ret) {
		proc_remove(proc_entry);
		free_all();
		return ret;
	}

	register_die_notifier(&probe_die_nb);

	timer_setup(&alive_timer, alive_tick, 0);
	alive_tick(&alive_timer);

	pr_info("crashlog: %d copies, earlier record: %s\n", nblocks,
		found_id ? "yes" : "no");

	return 0;
}

static void __exit crashlog_exit(void)
{
	timer_delete_sync(&alive_timer);
	unregister_die_notifier(&probe_die_nb);
	kmsg_dump_unregister(&crash_dumper);
	proc_remove(proc_entry);
	free_all();
}

module_init(crashlog_init);
module_exit(crashlog_exit);

MODULE_DESCRIPTION("Keep the last kernel log in RAM over a warm reset");
MODULE_LICENSE("GPL");

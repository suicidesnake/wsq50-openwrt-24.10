// SPDX-License-Identifier: GPL-2.0
/*
 * Sample what every CPU is running, for a kernel without perf events.
 *
 * Write a number of seconds to /proc/cpuprof to start, 0 to stop and free the
 * samples. A timer on each CPU then stores the interrupted PC and LR about
 * once per millisecond and stops on its own. Read the file afterwards to get a
 * struct prof_hdr and the samples of CPU 0, 1, ... one after the other.
 *
 * Code that runs with interrupts off is seen late: it shows up where the
 * interrupts are turned on again.
 */
#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/gfp.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/preempt.h>
#include <linux/proc_fs.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <asm/irq_regs.h>

#define PROF_MAGIC	0x31465250	/* "PRF1" */
#define PROF_CPUS	4
#define PROF_MAX_SECS	120
/* The period is 900 to 1100 us, so that it does not follow other timers */
#define PERIOD_MIN_US	900
#define PERIOD_SPAN_US	201

/* The samples are in lowmem blocks: no vmalloc faults in the interrupt */
#define CHUNK_ORDER	4
#define CHUNK_BYTES	(PAGE_SIZE << CHUNK_ORDER)
#define CHUNK_SAMPLES	(CHUNK_BYTES / sizeof(struct prof_sample))
#define MAX_SAMPLES	(PROF_MAX_SECS * 1000000 / PERIOD_MIN_US + 16)
#define MAX_CHUNKS	(MAX_SAMPLES / (65536 / 16) + 1)

enum { CTX_USER, CTX_IDLE, CTX_TASK, CTX_SOFTIRQ };

struct prof_sample {
	u32 pc;
	u32 lr;
	u32 info;	/* bits 0-1 context, bit 2 BH off, bits 3-31 pid */
	u32 us;		/* since the start */
};

struct prof_hdr {
	u32 magic;
	u32 cpus;
	u32 seconds;
	u32 sample_size;
	u32 count[PROF_CPUS];
	u32 overruns[PROF_CPUS];	/* periods that passed unseen */
};

struct prof_cpu {
	struct hrtimer timer;
	struct prof_sample *chunk[MAX_CHUNKS];
	u32 count, limit, overruns, rnd;
	bool used;
};

static struct prof_cpu prof[PROF_CPUS];
static struct prof_hdr prof_hdr;
static ktime_t prof_start, prof_end;
static atomic_t prof_running = ATOMIC_INIT(0);
static DEFINE_MUTEX(prof_lock);
static struct proc_dir_entry *prof_entry;

static enum hrtimer_restart prof_tick(struct hrtimer *t)
{
	struct prof_cpu *p = container_of(t, struct prof_cpu, timer);
	struct pt_regs *regs = get_irq_regs();
	ktime_t now = ktime_get();
	struct prof_sample *s;
	u32 ctx;
	u64 n;

	if (ktime_after(now, prof_end) || p->count >= p->limit) {
		atomic_dec(&prof_running);
		return HRTIMER_NORESTART;
	}

	if (regs) {
		s = &p->chunk[p->count / CHUNK_SAMPLES][p->count % CHUNK_SAMPLES];

		if (user_mode(regs))
			ctx = CTX_USER;
		else if (in_serving_softirq())
			ctx = CTX_SOFTIRQ;
		else if (is_idle_task(current))
			ctx = CTX_IDLE;
		else
			ctx = CTX_TASK;
		if (softirq_count())
			ctx |= 4;

		s->pc = instruction_pointer(regs);
		s->lr = regs->ARM_lr;
		s->info = ctx | (u32)current->pid << 3;
		s->us = ktime_us_delta(now, prof_start);
		p->count++;
	}

	p->rnd = p->rnd * 1664525 + 1013904223;
	n = hrtimer_forward(t, now,
			    us_to_ktime(PERIOD_MIN_US +
					(p->rnd >> 16) % PERIOD_SPAN_US));
	if (n > 1)
		p->overruns += n - 1;

	return HRTIMER_RESTART;
}

static void prof_start_cpu(void *unused)
{
	struct prof_cpu *p = &prof[smp_processor_id()];

	hrtimer_start(&p->timer, us_to_ktime(PERIOD_MIN_US),
		      HRTIMER_MODE_REL_PINNED_HARD);
}

/* All of these run with prof_lock held */

static void prof_stop(void)
{
	int cpu;

	for (cpu = 0; cpu < PROF_CPUS; cpu++)
		hrtimer_cancel(&prof[cpu].timer);
	atomic_set(&prof_running, 0);
}

static void prof_free(void)
{
	int cpu, i;

	for (cpu = 0; cpu < PROF_CPUS; cpu++) {
		for (i = 0; i < MAX_CHUNKS; i++) {
			free_pages((unsigned long)prof[cpu].chunk[i], CHUNK_ORDER);
			prof[cpu].chunk[i] = NULL;
		}
		prof[cpu].count = 0;
		prof[cpu].used = false;
	}
}

static int prof_begin(u32 seconds)
{
	u32 limit = seconds * 1000000 / PERIOD_MIN_US + 16;
	u32 chunks = DIV_ROUND_UP(limit, CHUNK_SAMPLES);
	int cpu, i, n = 0;

	BUILD_BUG_ON(sizeof(struct prof_sample) != 16);
	BUILD_BUG_ON(MAX_CHUNKS * CHUNK_SAMPLES < MAX_SAMPLES);

	prof_free();

	cpus_read_lock();
	for_each_online_cpu(cpu) {
		if (cpu >= PROF_CPUS)
			continue;
		for (i = 0; i < chunks; i++) {
			prof[cpu].chunk[i] = (void *)
				__get_free_pages(GFP_KERNEL | __GFP_NOWARN |
						 __GFP_NORETRY, CHUNK_ORDER);
			if (!prof[cpu].chunk[i]) {
				cpus_read_unlock();
				prof_free();
				return -ENOMEM;
			}
		}
		prof[cpu].limit = limit;
		prof[cpu].overruns = 0;
		prof[cpu].rnd = 12345 + cpu * 7919;
		prof[cpu].used = true;
		n++;
	}

	prof_hdr.seconds = seconds;
	prof_start = ktime_get();
	prof_end = ktime_add_ms(prof_start, seconds * 1000);
	atomic_set(&prof_running, n);
	for (cpu = 0; cpu < PROF_CPUS; cpu++)
		if (prof[cpu].used)
			smp_call_function_single(cpu, prof_start_cpu, NULL, 1);
	cpus_read_unlock();

	return 0;
}

static ssize_t prof_write(struct file *file, const char __user *buf,
			  size_t len, loff_t *pos)
{
	u32 seconds;
	int ret;

	ret = kstrtou32_from_user(buf, len, 10, &seconds);
	if (ret)
		return ret;
	if (seconds > PROF_MAX_SECS)
		return -EINVAL;

	mutex_lock(&prof_lock);
	if (!seconds) {
		prof_stop();
		prof_free();
	} else if (atomic_read(&prof_running)) {
		ret = -EBUSY;
	} else {
		prof_stop();
		ret = prof_begin(seconds);
	}
	mutex_unlock(&prof_lock);

	return ret ? ret : len;
}

static ssize_t prof_read(struct file *file, char __user *buf, size_t len,
			 loff_t *pos)
{
	loff_t off = *pos;
	const char *src;
	size_t part;
	ssize_t ret = 0;
	int cpu;

	if (off < 0)
		return -EINVAL;

	mutex_lock(&prof_lock);
	if (atomic_read(&prof_running)) {
		ret = -EBUSY;
		goto out;
	}
	/* A timer may have counted down but not returned yet */
	prof_stop();

	prof_hdr.magic = PROF_MAGIC;
	prof_hdr.cpus = PROF_CPUS;
	prof_hdr.sample_size = sizeof(struct prof_sample);
	for (cpu = 0; cpu < PROF_CPUS; cpu++) {
		prof_hdr.count[cpu] = prof[cpu].count;
		prof_hdr.overruns[cpu] = prof[cpu].overruns;
	}

	if (off < sizeof(prof_hdr)) {
		src = (const char *)&prof_hdr + off;
		part = sizeof(prof_hdr) - off;
		goto copy;
	}
	off -= sizeof(prof_hdr);

	for (cpu = 0; cpu < PROF_CPUS; cpu++) {
		u32 bytes = prof[cpu].count * sizeof(struct prof_sample);

		if (off < bytes) {
			u32 o = off;

			src = (const char *)prof[cpu].chunk[o / CHUNK_BYTES] +
			      o % CHUNK_BYTES;
			part = min_t(u32, bytes - o,
				     CHUNK_BYTES - o % CHUNK_BYTES);
			goto copy;
		}
		off -= bytes;
	}
	goto out;

copy:
	part = min(part, len);
	if (copy_to_user(buf, src, part)) {
		ret = -EFAULT;
	} else {
		*pos += part;
		ret = part;
	}
out:
	mutex_unlock(&prof_lock);
	return ret;
}

static const struct proc_ops prof_ops = {
	.proc_read	= prof_read,
	.proc_write	= prof_write,
	.proc_lseek	= default_llseek,
};

static int __init prof_init(void)
{
	int cpu;

	for (cpu = 0; cpu < PROF_CPUS; cpu++)
		hrtimer_setup(&prof[cpu].timer, prof_tick, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL_PINNED_HARD);

	prof_entry = proc_create("cpuprof", 0600, NULL, &prof_ops);
	return prof_entry ? 0 : -ENOMEM;
}

static void __exit prof_exit(void)
{
	proc_remove(prof_entry);
	mutex_lock(&prof_lock);
	prof_stop();
	prof_free();
	mutex_unlock(&prof_lock);
}

module_init(prof_init);
module_exit(prof_exit);
MODULE_DESCRIPTION("Sample what every CPU is running");
MODULE_LICENSE("GPL");

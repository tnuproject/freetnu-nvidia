/*
 * What both images (nvidia.kmod and nvidia-modeset.kmod) are built on:
 * memory, semaphores, threads that run queued work, timers.
 * SPDX-License-Identifier: MIT
 */
#include "kern.h"

struct block { uint64_t size, magic; };
#define MAGIC 0x6e76696469612121ull

void *
nvk_alloc(size_t size)
{
	struct block *b;

	if (size > (4ull << 30))
		return NULL;
	b = freetnu_alloc(size + sizeof(*b), 16);
	if (b == NULL)
		return NULL;
	b->size = size;
	b->magic = MAGIC;
	memset(b + 1, 0, size);
	return b + 1;
}

void
nvk_free(void *p)
{
	struct block *b = (struct block *)p - 1;

	if (p == NULL)
		return;
	if (b->magic != MAGIC)
		freetnu_panic("nvidia: memory freed that is not allocated, or was overwritten");
	b->magic = 0;
	freetnu_free(b, b->size + sizeof(*b), 16);
}

void
nvk_log(const char *f, ...)
{
	static char text[1024];
	va_list ap;

	va_start(ap, f);
	vsnprintf(text, sizeof(text), f, ap);
	va_end(ap);
	freetnu_log(text, strlen(text));
}

void
ksem_down(struct ksem *s)
{
	while (s->count == 0) {
		s->waiters++;
		freetnu_ksleep(s, 0, 0);
		s->waiters--;
	}
	s->count--;
}

int
ksem_down_intr(struct ksem *s)
{
	int r;

	while (s->count == 0) {
		s->waiters++;
		r = freetnu_ksleep(s, 0, 1);
		s->waiters--;
		if (r == 2) {
			/* the wake-up may have been meant for us */
			if (s->count != 0 && s->waiters != 0)
				freetnu_kwakeup(s, 1);
			return -E_INTR;
		}
	}
	s->count--;
	return 0;
}

int
ksem_try(struct ksem *s)
{
	if (s->count == 0)
		return 0;
	s->count--;
	return 1;
}

void
ksem_up(struct ksem *s)
{
	s->count++;
	if (s->waiters != 0)
		freetnu_kwakeup(s, 1);
}

static inline uint64_t
irq_save(void)
{
	uint64_t f;

	__asm__ volatile("pushfq; popq %0; cli" : "=r"(f) :: "memory");
	return f;
}

static inline void
irq_restore(uint64_t f)
{
	if (f & 0x200)
		__asm__ volatile("sti" ::: "memory");
}

static void
kqueue_run(void *arg)
{
	struct kqueue *q = arg;
	struct kwork *w;
	void (*fn)(void *);
	void *warg;
	uint64_t f, seen;

	for (;;) {
		for (;;) {
			f = irq_save();
			w = q->head;
			if (w == NULL) {
				seen = q->seq;
				irq_restore(f);
				break;
			}
			q->head = w->next;
			if (q->head == NULL)
				q->tail = NULL;
			w->queued = 0;
			fn = w->fn;
			warg = w->arg;
			irq_restore(f);
			/* w may be freed, or queued again, by the function */
			fn(warg);
			q->done++;
			freetnu_kwakeup(&q->done, 0);
			if (q->head != NULL)
				freetnu_yield();
		}
		if (q->stop)
			break;
		freetnu_ksleep_seq(q, &q->seq, seen, 0, 0);
	}
	q->started = 0;
	freetnu_kwakeup(&q->done, 0);
}

void
kqueue_start(struct kqueue *q, const char *name)
{
	if (q->started)
		return;
	memset(q, 0, sizeof(*q));
	q->started = 1;
	freetnu_kthread_spawn(kqueue_run, q, name);
}

int
kqueue_put(struct kqueue *q, struct kwork *w, void (*fn)(void *), void *arg)
{
	uint64_t f = irq_save();

	if (!q->started) {
		irq_restore(f);
		return 0;
	}
	if (w->queued) {
		q->seq++;
		irq_restore(f);
		freetnu_kwakeup(q, 0);
		return 0;
	}
	w->fn = fn;
	w->arg = arg;
	w->queued = 1;
	w->next = NULL;
	if (q->tail != NULL)
		q->tail->next = w;
	else
		q->head = w;
	q->tail = w;
	q->put++;
	q->seq++;
	irq_restore(f);
	freetnu_kwakeup(q, 0);
	return 1;
}

void
kqueue_flush(struct kqueue *q)
{
	uint64_t want = q->put;

	while (q->started && q->done < want)
		freetnu_ksleep(&q->done, 0, 0);
}

void
kqueue_stop(struct kqueue *q)
{
	uint64_t f;

	if (!q->started)
		return;
	f = irq_save();
	q->stop = 1;
	q->seq++;
	irq_restore(f);
	freetnu_kwakeup(q, 0);
	while (q->started)
		freetnu_ksleep(&q->done, 0, 0);
}

static struct ktimer *timers, *running;
static char timers_changed;
static volatile uint64_t timers_seq;

static void
timer_run(void *unused)
{
	struct ktimer *t, **p;
	uint64_t now, next, f, seen;
	void (*fn)(void *);
	void *arg;

	for (;;) {
		f = irq_save();
		now = freetnu_uptime_us();
		next = 0;
		for (p = &timers; (t = *p) != NULL; p = &t->next) {
			if (t->at <= now)
				break;
			if (next == 0 || t->at < next)
				next = t->at;
		}
		if (t != NULL) {
			*p = t->next;
			t->at = 0;
			running = t;
			fn = t->fn;
			arg = t->arg;
			irq_restore(f);
			fn(arg);
			running = NULL;
			freetnu_kwakeup(&running, 0);
			continue;
		}
		seen = timers_seq;
		irq_restore(f);
		freetnu_ksleep_seq(&timers_changed, &timers_seq, seen,
		    next == 0 ? 0 : (next - now + 999) / 1000, 0);
	}
}

void ktimer_start(void) { freetnu_kthread_spawn(timer_run, NULL, "nvidia timer"); }

static void
timer_remove(struct ktimer *t)
{
	struct ktimer **p;

	for (p = &timers; *p != NULL; p = &(*p)->next)
		if (*p == t) {
			*p = t->next;
			break;
		}
	t->at = 0;
}

void
ktimer_set(struct ktimer *t, void (*fn)(void *), void *arg, uint64_t us)
{
	uint64_t f = irq_save();

	if (t->at != 0)
		timer_remove(t);
	t->fn = fn;
	t->arg = arg;
	t->at = freetnu_uptime_us() + us;
	t->next = timers;
	timers = t;
	timers_seq++;
	irq_restore(f);
	freetnu_kwakeup(&timers_changed, 0);
}

void
ktimer_cancel(struct ktimer *t)
{
	uint64_t f = irq_save();

	if (t->at != 0)
		timer_remove(t);
	irq_restore(f);
	/* the callback may itself be what cancels */
	while (running == t && freetnu_can_sleep() && t->at == 0) {
		if (freetnu_ksleep(&running, 200, 0) == 1)
			break;
	}
}

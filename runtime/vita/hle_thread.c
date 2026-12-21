/* Vita HLE: threads, lightweight mutexes/conditions, memory blocks, TLS keys, time, standard output.
 *
 * Guest threads are host threads (pthreads on both the Xbox 360 and the PC test), each with its own Cpu, guest stack
 * and TLS block. A lightweight mutex or condition is identified by its guest work area; the host keeps the real
 * pthread object for it in a table. */
#include "vita_runtime.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../../memory/guest_memory.h"
#include "../../memory/host_pages.h"
#include "xsdk/log.h"

#if defined(__PPC__) || defined(__powerpc__)
#include "xsdk/thread.h"
#endif

#define SCE_KERNEL_ERROR_UNKNOWN_UID 0x80020001u
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT 0x80028005u
#define SCE_KERNEL_ERROR_LW_MUTEX_NOT_OWNED 0x80028117u
#define SCE_KERNEL_ERROR_NO_MEMORY 0x80020190u

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* the runtime's own locks (g_mx under every lwmutex call, ~1300 a frame on the main thread, and g_lock), held for well
 * under a microsecond: on the console a pthread mutex is a critical section with no spin, so a thread finding it taken
 * went to sleep in the kernel and was woken by the unlock, tens of microseconds for each of the main, Render and
 * Particle threads colliding on six hardware threads. It tries again for a moment first (the holder runs elsewhere),
 * the hardware thread's priority lowered meanwhile so a holder on the same core gets its cycles. Collisions are
 * counted for the log: tried again, and still slept */
static volatile uint32_t g_lock_spun, g_lock_slept;
static void lock_spin(pthread_mutex_t *m)
{
	if (pthread_mutex_trylock(m) == 0)
		return;
	for (int i = 0; i < 200; ++i) {
#if defined(__PPC__) || defined(__powerpc__)
		__asm__ volatile("or 1,1,1\n\tor 1,1,1\n\tor 1,1,1\n\tor 2,2,2" ::: "memory");
#endif
		if (pthread_mutex_trylock(m) == 0) {
			__atomic_add_fetch(&g_lock_spun, 1u, __ATOMIC_RELAXED);
			return;
		}
	}
	__atomic_add_fetch(&g_lock_slept, 1u, __ATOMIC_RELAXED);
	pthread_mutex_lock(m);
}
/* and the main thread's time in the lwmutex calls (13-15% of its busy time in console profiles, which also count
 * the waits for a lock another thread holds), in the timebase's ticks: cheap to read */
static uint64_t g_lw_main_ticks;
static inline uint64_t lw_ticks(void)
{
#if defined(__PPC__) || defined(__powerpc__)
	return __builtin_ppc_get_timebase();
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec) / 20u; /* (~ the console's 50 MHz) */
#endif
}
void gow_hle_lock_stats(uint32_t *spun, uint32_t *slept, uint64_t *lw_main_us)
{
	*spun = g_lock_spun;
	*slept = g_lock_slept;
	*lw_main_us = g_lw_main_ticks / 50u; /* (49.875 MHz on the console) */
}

/* ---- kernel objects ---- */
enum ObjKind { OBJ_FREE, OBJ_THREAD, OBJ_MEMBLOCK, OBJ_LWMUTEX, OBJ_LWCOND, OBJ_MUTEX };

typedef struct {
	int kind;
	uint32_t uid;
	char name[32];
	/* thread */
	uint32_t entry, stack, stack_size, priority, exit_status;
	bool started, finished;
	pthread_t host;
	pthread_cond_t ended;
	/* memory block */
	uint32_t base, size;
	/* lightweight mutex / condition: the guest work area and the host object */
	uint32_t work;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	uint32_t owner_mutex; /* condition: the work area of its mutex */
	bool recursive;
	uint32_t mowner, mcount; /* mutexes: the owning thread (mutex_self) and its lock count; cond: released */
	/* mutexes: the threads waiting, in the order they came, with the count each locks: an unlock hands the lock to the
	 * first (the Vita's kernel does), so no thread that comes later takes it in between */
	uint32_t q_id[32], q_n[32];
	uint32_t q_head, q_len;
	uint32_t sleepers;    /* mutexes: threads asleep on cond (under g_mx) */
	uint32_t fast;        /* mutexes: the state without g_mx (see mx_slow) */
	bool delete_on_exit;  /* thread: deleted (or ExitDeleteThread): its stack goes back when it ends */
} Obj;

#define MAX_OBJS 1024
static Obj g_objs[MAX_OBJS];
static uint32_t g_next_uid = 0x40010001u;

static Obj *obj_new(int kind, const char *name)
{
	for (int i = 0; i < MAX_OBJS; ++i) {
		if (g_objs[i].kind == OBJ_FREE) {
			Obj *o = &g_objs[i];
			memset(o, 0, sizeof *o);
			o->kind = kind;
			o->uid = g_next_uid;
			g_next_uid += 2;
			if (name)
				snprintf(o->name, sizeof o->name, "%s", name);
			return o;
		}
	}
	gow_vita_stop("out of kernel objects");
}

/* where an object was last found, by uid and by work area (index + 1; checked on each use, so an object deleted or
 * replaced since only costs the search again): the search over the table (objects of 400 bytes, a cache miss each) took
 * ~2-3 us, and GoW II's main thread locks and unlocks lightweight mutexes up to 3600 times a frame (~10% of it) */
static uint16_t g_uid_cache[MAX_OBJS], g_work_cache[MAX_OBJS];

static Obj *obj_by_uid(uint32_t uid, int kind)
{
	uint32_t slot = (uid >> 1) & (MAX_OBJS - 1u), c = g_uid_cache[slot];
	if (c && g_objs[c - 1u].kind == kind && g_objs[c - 1u].uid == uid)
		return &g_objs[c - 1u];
	for (int i = 0; i < MAX_OBJS; ++i)
		if (g_objs[i].kind == kind && g_objs[i].uid == uid) {
			g_uid_cache[slot] = (uint16_t)(i + 1);
			return &g_objs[i];
		}
	return 0;
}

static Obj *obj_by_work(uint32_t work, int kind)
{
	uint32_t slot = ((work >> 2) ^ (work >> 12)) & (MAX_OBJS - 1u), c = g_work_cache[slot];
	if (c && g_objs[c - 1u].kind == kind && g_objs[c - 1u].work == work)
		return &g_objs[c - 1u];
	for (int i = 0; i < MAX_OBJS; ++i)
		if (g_objs[i].kind == kind && g_objs[i].work == work) {
			g_work_cache[slot] = (uint16_t)(i + 1);
			return &g_objs[i];
		}
	return 0;
}

static void guest_name(uint32_t address, char *out, size_t size)
{
	size_t n = 0;
	if (address)
		for (; n + 1 < size; ++n) {
			uint8_t ch = RD8(address + (uint32_t)n);
			if (!ch)
				break;
			out[n] = (char)ch;
		}
	out[n] = 0;
}

/* ---- mutexes, lightweight and kernel ----
 * The Vita's semantics, kept here rather than borrowed from the host's pthread mutexes: an owner and a lock count,
 * waiters sleeping on the object's condition. Bink unlocks mutexes its thread doesn't own; glibc refused that, but
 * the Xbox 360's pthreads let it through and left the mutex held for good (the intro movie froze). */
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
/* what a lock reads of its thread, in one variable: each __thread variable is a call on this toolchain (an emulated
 * TLS lookup), and a lock and unlock made eight, ~1000 times a frame on the main thread in fights */
typedef struct {
	uint32_t id; /* mutex_self's */
	int held;    /* locks (lightweight and kernel mutexes) this thread owns */
	bool fios;   /* one of FIOS's threads (they take turns: see the Vita's scheduling, below) */
} MxThread;
static __thread MxThread t_mx;
#define t_held t_mx.held
#define t_fios t_mx.fios
static uint32_t g_next_mutex_id;

static uint32_t mutex_self_of(MxThread *t)
{
	if (!t->id)
		t->id = __atomic_add_fetch(&g_next_mutex_id, 1u, __ATOMIC_RELAXED);
	return t->id;
}
static uint32_t mutex_self(void) { return mutex_self_of(&t_mx); }

/* The lock without g_mx: 91% of the calls in fights lock a free mutex no one waits for, and almost all the rest lock
 * again one the thread holds (~2800 calls a frame, 0.7-0.9 ms of the main thread on the console, each taking the one
 * g_mx the Render and Particle threads take too). o->fast is the whole state while no one waits: 0 free, or the owner
 * (mutex_self, under 0x8000) << 16 | its count, changed by one compare-and-swap. A thread that must wait, or anything
 * else under g_mx, first makes it MX_SLOW (mx_slow): the owner and count move to mowner and mcount, and the owner's
 * next compare-and-swap fails, so it unlocks under g_mx and wakes whoever waits. Fast again when a release under g_mx
 * leaves the mutex free with no one queued or asleep on it (mx_release_locked) */
#define MX_SLOW 0x80000000u
static void mx_slow(Obj *o) /* (under g_mx) */
{
	uint32_t w = __atomic_load_n(&o->fast, __ATOMIC_ACQUIRE);
	while (w != MX_SLOW)
		if (__atomic_compare_exchange_n(&o->fast, &w, MX_SLOW, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			o->mowner = w >> 16;
			o->mcount = w & 0xFFFFu;
			return;
		}
}
/* locked (n more times) without g_mx, if no one waits: false, nothing done */
static inline bool mx_fast_lock(Obj *o, uint32_t me, uint32_t n)
{
	uint32_t w = 0;
	if (me >= 0x8000u || n >= 0x10000u)
		return false;
	if (__atomic_compare_exchange_n(&o->fast, &w, me << 16 | n, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		t_mx.held++;
		return true;
	}
	return w != MX_SLOW && w >> 16 == me && (w & 0xFFFFu) + n < 0x10000u &&
		__atomic_compare_exchange_n(&o->fast, &w, w + n, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline bool mx_fast_unlock(Obj *o, uint32_t me, uint32_t n)
{
	uint32_t w = __atomic_load_n(&o->fast, __ATOMIC_RELAXED);
	if (w == MX_SLOW || w >> 16 != me || (w & 0xFFFFu) < n)
		return false;
	const uint32_t left = (w & 0xFFFFu) - n;
	if (!__atomic_compare_exchange_n(&o->fast, &w, left ? w - n : 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
		return false;
	if (!left)
		t_mx.held--;
	return true;
}

static void mx_init(Obj *o, uint32_t count)
{
	pthread_cond_init(&o->cond, 0);
	o->mcount = count;
	o->mowner = count ? mutex_self() : 0u;
	o->q_head = o->q_len = 0;
	o->sleepers = 0;
	__atomic_store_n(&o->fast, count ? MX_SLOW : 0u, __ATOMIC_RELEASE);
}

/* diagnostics: each thread's last lock operations (op, work area, the import call they were at), dumped with the
 * mutexes held when the game stops drawing */
static struct LockHist {
	struct {
		char op;
		uint32_t work;
		uint64_t k;
	} e[24];
	uint32_t n;
} __attribute__((aligned(128))) g_lockhist[32]; /* (a thread's own cache lines: the counts side by side in one line went
                                                 * between the cores at every lock) */
static void lock_note_of(uint32_t me, char op, uint32_t work)
{
	if (me >= 32u)
		return;
	uint32_t i = g_lockhist[me].n++ % 24u;
	g_lockhist[me].e[i].op = op;
	g_lockhist[me].e[i].work = work;
	g_lockhist[me].e[i].k = gow_vita_import_calls();
}
static void lock_note(char op, uint32_t work) { lock_note_of(mutex_self(), op, work); }
static void gow_hle_block_begin_from(uint32_t prefer, void *from);
#define gow_hle_block_begin_for(p) gow_hle_block_begin_from((p), __builtin_return_address(0))

/* a lock held by another thread is waited for; the owner locks again (recursion) */
/* the thread's place in o's queue taken out (it got the lock some other way) */
static void mx_dequeue(Obj *o, uint32_t me)
{
	for (uint32_t k = 0; k < o->q_len; ++k) {
		uint32_t at = (o->q_head + k) % 32u;
		if (o->q_id[at] != me)
			continue;
		for (uint32_t j = k; j + 1u < o->q_len; ++j) {
			uint32_t a = (o->q_head + j) % 32u, b = (o->q_head + j + 1u) % 32u;
			o->q_id[a] = o->q_id[b];
			o->q_n[a] = o->q_n[b];
		}
		o->q_len--;
		return;
	}
}

/* o let go by the current thread: handed to the first thread waiting when the current thread isn't one of FIOS's (on
 * the Vita it runs on another core: its unlock gives the lock to the waiting thread), else free, for whoever has the
 * turn (on the Vita's one core the running thread may take it again before the waiting one runs) */
static void mx_release_locked(Obj *o, const MxThread *t)
{
	o->mowner = 0;
	o->mcount = 0;
	if (o->q_len && !t->fios) {
		o->mowner = o->q_id[o->q_head];
		o->mcount = o->q_n[o->q_head];
		o->q_head = (o->q_head + 1u) % 32u;
		o->q_len--;
	}
	if (o->sleepers)
		pthread_cond_broadcast(&o->cond);
	else if (!o->mcount && !o->q_len)
		__atomic_store_n(&o->fast, 0u, __ATOMIC_RELEASE);
}

/* a lock held by another thread is waited for, in o's queue; the owner locks again (recursion). The two ways a lock
 * comes free (mx_release_locked) are each what kept FIOS's threads from waiting for each other: SceFiosIO held
 * SceFiosScheduler and waited for the SceFiosChunk the main thread held; let go free, SceFiosCallback, which had the
 * turn, took SceFiosChunk and then waited for SceFiosScheduler. Handed over always, SceFiosIO let SceFiosChunk go to
 * SceFiosCallback, took SceFiosScheduler and wanted SceFiosChunk back. */
/* asleep on o's condition until it's let go (or the deadline): counted, so an unlock with no one asleep wakes no one */
static int mx_sleep(Obj *o, const struct timespec *deadline)
{
	o->sleepers++;
	int r = deadline ? pthread_cond_timedwait(&o->cond, &g_mx, deadline) : pthread_cond_wait(&o->cond, &g_mx);
	o->sleepers--;
	return r;
}
static bool mx_lock_until(Obj *o, uint32_t n, const struct timespec *deadline);
static void mx_lock(Obj *o, uint32_t n) { mx_lock_until(o, n, 0); }

/* mx_lock, giving up at deadline (absolute, CLOCK_REALTIME; NULL never): false then, the lock not taken. FIOS locks
 * SceFiosChunk with a timeout while holding SceFiosScheduler, and backs off when it runs out: waiting for ever there,
 * SceFiosIO and SceFiosCallback waited for each other (the boot's deadlock) */
static bool mx_lock_until(Obj *o, uint32_t n, const struct timespec *deadline)
{
	MxThread *t = &t_mx; /* (looked up once) */
	uint32_t me = mutex_self_of(t);
	if (mx_fast_lock(o, me, n)) {
		lock_note_of(me, 'L', o->work);
		return true;
	}
	lock_spin(&g_mx);
	mx_slow(o);
	/* a thread not of FIOS's (another core on the Vita) takes a free lock only if no one waits for it: it waited behind
	 * them (it took SceFiosChunk ahead of the FIOS thread waiting for it and, letting it go, handed it to that thread,
	 * which then waited for the SceFiosScheduler the next one held) */
	bool busy = (o->mcount && o->mowner != me) || (!o->mcount && !t->fios && o->q_len);
	if (busy) {
		lock_note_of(me, 'w', o->work);
		bool queued = o->q_len < 32u;
		if (queued) {
			uint32_t at = (o->q_head + o->q_len++) % 32u;
			o->q_id[at] = me;
			o->q_n[at] = n;
		}
		uint32_t owner = o->mowner;
		pthread_mutex_unlock(&g_mx);
		gow_hle_block_begin_for(owner); /* the owner runs next and lets it go */
		lock_spin(&g_mx);
		bool have_turn = false, timed_out = false;
		for (;;) {
			mx_slow(o); /* (g_mx was let go) */
			if (o->mowner == me) {
				t->held++; /* handed over, with its count */
				break;
			}
			if (!o->mcount && !t->fios) {
				/* free, and no FIOS turn: taken at the queue's head (or with no queue) */
				if (!queued || (o->q_len && o->q_id[o->q_head] == me)) {
					if (queued)
						mx_dequeue(o, me);
					o->mowner = me;
					o->mcount = n;
					t->held++;
					break;
				}
				if (deadline && mx_sleep(o, deadline) == ETIMEDOUT && o->mowner != me) {
					if (queued)
						mx_dequeue(o, me);
					timed_out = true;
					break;
				}
				if (!deadline)
					mx_sleep(o, 0);
				continue;
			}
			if (!o->mcount) {
				/* free: taken with the turn in hand */
				if (!have_turn) {
					pthread_mutex_unlock(&g_mx);
					gow_hle_block_end();
					have_turn = true;
					lock_spin(&g_mx);
					continue;
				}
				if (queued)
					mx_dequeue(o, me);
				o->mowner = me;
				o->mcount = n;
				t->held++;
				break;
			}
			if (have_turn) {
				/* taken by another meanwhile: the turn back to it */
				owner = o->mowner;
				pthread_mutex_unlock(&g_mx);
				gow_hle_block_begin_for(owner);
				have_turn = false;
				lock_spin(&g_mx);
				continue;
			}
			if (deadline) {
				if (mx_sleep(o, deadline) == ETIMEDOUT && o->mowner != me && o->mcount) {
					if (queued)
						mx_dequeue(o, me);
					timed_out = true;
					break;
				}
			} else {
				mx_sleep(o, 0);
			}
		}
		if (!have_turn) {
			pthread_mutex_unlock(&g_mx);
			gow_hle_block_end();
			lock_spin(&g_mx);
			mx_slow(o);
		}
		if (timed_out) {
			lock_note_of(me, 'x', o->work);
			/* (handed over while the turn was being taken back: kept) */
			if (o->mowner != me) {
				pthread_mutex_unlock(&g_mx);
				return false;
			}
			t->held++;
		}
	} else {
		if (!o->mcount)
			t->held++;
		o->mowner = me;
		o->mcount += n;
	}
	lock_note_of(me, 'L', o->work);
	pthread_mutex_unlock(&g_mx);
	return true;
}

static bool mx_trylock(Obj *o, uint32_t n)
{
	MxThread *t = &t_mx; /* (looked up once) */
	uint32_t me = mutex_self_of(t);
	if (mx_fast_lock(o, me, n)) {
		lock_note_of(me, 'T', o->work);
		return true;
	}
	lock_spin(&g_mx);
	mx_slow(o);
	bool ok = (!o->mcount && (t->fios || !o->q_len)) || (o->mcount && o->mowner == me);
	if (ok) {
		if (!o->mcount)
			t->held++;
		o->mowner = me;
		o->mcount += n;
	}
	lock_note_of(me, ok ? 'T' : 't', o->work);
	pthread_mutex_unlock(&g_mx);
	return ok;
}

/* false: not the owner, or more unlocks than locks */
static bool mx_unlock(Obj *o, uint32_t n)
{
	MxThread *t = &t_mx; /* (looked up once) */
	uint32_t me = mutex_self_of(t);
	if (mx_fast_unlock(o, me, n)) {
		lock_note_of(me, 'U', o->work);
		return true;
	}
	lock_spin(&g_mx);
	mx_slow(o);
	bool ok = o->mcount >= n && o->mowner == me;
	if (ok) {
		o->mcount -= n;
		if (!o->mcount) {
			t->held--;
			mx_release_locked(o, t);
		}
		lock_note_of(me, 'U', o->work);
	}
	pthread_mutex_unlock(&g_mx);
	return ok;
}

/* the mutexes held now, and by which thread (gow_hle_thread_mutex_id: each thread's id here) */
uint32_t gow_hle_thread_mutex_id(void) { return mutex_self(); }
void gow_hle_dump_mutexes(void)
{
	lock_spin(&g_mx);
	for (int i = 0; i < MAX_OBJS; ++i) {
		Obj *o = &g_objs[i];
		if ((o->kind == OBJ_LWMUTEX || o->kind == OBJ_MUTEX) && (mx_slow(o), o->mcount))
			xsdk_log_write("vita:   %s %-20s work %08X held %u times by thread id %u", o->kind == OBJ_LWMUTEX ? "lwmutex" : "mutex",
				o->name, (unsigned)o->work, (unsigned)o->mcount, (unsigned)o->mowner);
	}
	pthread_mutex_unlock(&g_mx);
	/* each thread's last lock operations: L locked, w waits for it, T tried and took, t tried and failed, U unlocked,
	 * C let go to wait on a condition, - turn given (to the thread after it), + turn taken */
	for (uint32_t id = 1; id < 32u; ++id) {
		uint32_t n = g_lockhist[id].n;
		if (!n)
			continue;
		char line[600];
		size_t o = (size_t)snprintf(line, sizeof line, "vita:   locks of thread id %u:", (unsigned)id);
		for (uint32_t j = n > 24u ? n - 24u : 0u; j < n && o < sizeof line - 24u; ++j)
			o += (size_t)snprintf(line + o, sizeof line - o, " %c%X@%u", g_lockhist[id].e[j % 24u].op,
				(unsigned)(g_lockhist[id].e[j % 24u].work & 0xFFFFu), (unsigned)(g_lockhist[id].e[j % 24u].k % 100000u));
		xsdk_log_write("%s", line);
	}
}

/* sceKernelCreateLwMutex(work, name, attr, init_count, opt) */
static void h_create_lwmutex(Cpu *c)
{
	char name[32];
	guest_name(A1, name, sizeof name);
	lock_spin(&g_lock);
	Obj *o = obj_by_work(A0, OBJ_LWMUTEX);
	if (!o)
		o = obj_new(OBJ_LWMUTEX, name);
	o->work = A0;
	o->recursive = (A2 & 0x200u) != 0;
	mx_init(o, A3);
	WR32(A0, o->uid);
	pthread_mutex_unlock(&g_lock);
	RET(0);
}

static Obj *lwmutex(uint32_t work)
{
	/* the cached object without the lock (~2800 lock and unlock calls a frame in fights, each taking g_lock just to
	 * find its object): a slot is only rewritten when a mutex is made or deleted, under the lock, and a mutex the game
	 * locks isn't being deleted */
	uint32_t slot = ((work >> 2) ^ (work >> 12)) & (MAX_OBJS - 1u), hit = __atomic_load_n(&g_work_cache[slot], __ATOMIC_ACQUIRE);
	if (hit && g_objs[hit - 1u].kind == OBJ_LWMUTEX && g_objs[hit - 1u].work == work)
		return &g_objs[hit - 1u];
	lock_spin(&g_lock);
	Obj *o = obj_by_work(work, OBJ_LWMUTEX);
	pthread_mutex_unlock(&g_lock);
	return o;
}

/* sceKernelLockLwMutex / sceKernelLockMutex (work or uid, count, timeout in microseconds or NULL): false when the
 * timeout ran out (written back as 0) */
static bool lock_with_timeout(Cpu *c, Obj *o)
{
	uint32_t n = A1 ? A1 : 1u;
	if (!A2 || !gow_guest_range_valid(A2, 4u)) {
		mx_lock(o, n);
		return true;
	}
	uint32_t us = RD32(A2);
	struct timespec dl;
	clock_gettime(CLOCK_REALTIME, &dl);
	dl.tv_sec += us / 1000000u;
	dl.tv_nsec += (long)(us % 1000000u) * 1000;
	if (dl.tv_nsec >= 1000000000L) {
		dl.tv_sec++;
		dl.tv_nsec -= 1000000000L;
	}
	if (mx_lock_until(o, n, &dl))
		return true;
	WR32(A2, 0);
	return false;
}

static __thread Obj *t_self; /* (the game's thread: NULL on the main thread) */
static void h_lock_lwmutex(Cpu *c)
{
	uint64_t t0 = lw_ticks();
	Obj *o = lwmutex(A0);
	if (!o) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	RET(lock_with_timeout(c, o) ? 0 : 0x80028005u /* WAIT_TIMEOUT */);
	if (!t_self)
		g_lw_main_ticks += lw_ticks() - t0;
}

static void h_trylock_lwmutex(Cpu *c)
{
	Obj *o = lwmutex(A0);
	if (!o) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	bool ok = mx_trylock(o, A1 ? A1 : 1u);
	static __thread uint32_t fails;
	if (ok) {
		fails = 0;
	} else if (t_held == 0 || ++fails >= 64u) {
		/* a FIOS thread trying again and again would keep the turn from the one holding the lock: it gives it up for
		 * a moment (GoW I's first level stopped loading, its calls spinning), to the owner first. Not while it holds
		 * locks of its own (on the Vita a try never gives the turn away: a thread that came in between took another
		 * lock, and the two waited for each other), unless it has tried long enough that the owner must run */
		fails = 0;
		lock_spin(&g_mx);
		mx_slow(o);
		uint32_t owner = o->mowner;
		pthread_mutex_unlock(&g_mx);
		gow_hle_block_begin_for(owner);
#if defined(__PPC__) || defined(__powerpc__)
		xsdk_thread_sleep(0);
#else
		sched_yield();
#endif
		gow_hle_block_end();
	}
	RET(ok ? 0 : 0x80028116u /* LW_MUTEX_FAILED_TO_OWN */);
}

static void h_unlock_lwmutex(Cpu *c)
{
	uint64_t t0 = lw_ticks();
	Obj *o = lwmutex(A0);
	if (!o) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	RET(mx_unlock(o, A1 ? A1 : 1u) ? 0 : SCE_KERNEL_ERROR_LW_MUTEX_NOT_OWNED);
	if (!t_self)
		g_lw_main_ticks += lw_ticks() - t0;
}

/* ---- kernel mutexes: the same, named by the uid they return ---- */
/* sceKernelCreateMutex(name, attr, init_count, opt) */
static void h_create_mutex(Cpu *c)
{
	char name[32];
	guest_name(A0, name, sizeof name);
	lock_spin(&g_lock);
	Obj *o = obj_new(OBJ_MUTEX, name);
	mx_init(o, A2);
	uint32_t uid = o->uid;
	pthread_mutex_unlock(&g_lock);
	RET(uid);
}

static Obj *kmutex(uint32_t uid)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_uid(uid, OBJ_MUTEX);
	pthread_mutex_unlock(&g_lock);
	return o;
}

static void h_lock_mutex(Cpu *c)
{
	Obj *o = kmutex(A0);
	if (!o) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	RET(lock_with_timeout(c, o) ? 0 : 0x80028005u /* WAIT_TIMEOUT */);
}

static void h_trylock_mutex(Cpu *c)
{
	Obj *o = kmutex(A0);
	if (!o) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	RET(mx_trylock(o, A1 ? A1 : 1u) ? 0 : 0x800201C7u /* SCE_KERNEL_ERROR_MUTEX_FAILED_TO_OWN */);
}

static void h_unlock_mutex(Cpu *c)
{
	Obj *o = kmutex(A0);
	if (!o) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	RET(mx_unlock(o, A1 ? A1 : 1u) ? 0 : 0x800201C8u /* SCE_KERNEL_ERROR_MUTEX_UNLOCK_UDF */);
}

static void h_delete_mutex(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_uid(A0, OBJ_MUTEX);
	if (o)
		o->kind = OBJ_FREE;
	pthread_mutex_unlock(&g_lock);
	RET(o ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}

/* sceKernelPowerTick(type): keeps the console awake; nothing to do */
static void h_power_tick(Cpu *c) { RET(0); }

static void h_delete_lwmutex(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_work(A0, OBJ_LWMUTEX);
	if (o)
		o->kind = OBJ_FREE;
	pthread_mutex_unlock(&g_lock);
	RET(0);
}

/* ---- lightweight conditions ---- */
/* sceKernelCreateLwCond(work, name, attr, lwmutex work, opt) */
static void h_create_lwcond(Cpu *c)
{
	char name[32];
	guest_name(A1, name, sizeof name);
	lock_spin(&g_lock);
	Obj *o = obj_by_work(A0, OBJ_LWCOND);
	if (!o)
		o = obj_new(OBJ_LWCOND, name);
	o->work = A0;
	o->owner_mutex = A3;
	pthread_cond_init(&o->cond, 0);
	WR32(A0, o->uid);
	pthread_mutex_unlock(&g_lock);
	RET(0);
}

static void h_wait_lwcond(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *cv = obj_by_work(A0, OBJ_LWCOND);
	Obj *m = cv ? obj_by_work(cv->owner_mutex, OBJ_LWMUTEX) : 0;
	pthread_mutex_unlock(&g_lock);
	if (!cv || !m) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	uint32_t me = mutex_self();
	gow_hle_block_begin();
	lock_spin(&g_mx);
	/* the mutex let go (however often it was locked), the condition waited for, the mutex taken back as it was */
	mx_slow(m);
	uint32_t held = m->mowner == me ? m->mcount : 1u;
	if (m->mowner == me && m->mcount)
		t_held--;
	lock_note('C', m->work);
	mx_release_locked(m, &t_mx);
	int r = 0;
	if (A1) {
		uint32_t us = RD32(A1);
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += us / 1000000u;
		ts.tv_nsec += (long)(us % 1000000u) * 1000;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		r = pthread_cond_timedwait(&cv->cond, &g_mx, &ts);
	} else {
		pthread_cond_wait(&cv->cond, &g_mx);
	}
	pthread_mutex_unlock(&g_mx);
	/* the turn first, then the mutex (mx_lock: never owning a lock while waiting for the turn) */
	gow_hle_block_end();
	mx_lock(m, held ? held : 1u);
	RET(r ? SCE_KERNEL_ERROR_WAIT_TIMEOUT : 0);
}

static void h_signal_lwcond(Cpu *c)
{
	Obj *cv;
	lock_spin(&g_lock);
	cv = obj_by_work(A0, OBJ_LWCOND);
	pthread_mutex_unlock(&g_lock);
	if (cv) {
		lock_spin(&g_mx);
		pthread_cond_signal(&cv->cond);
		pthread_mutex_unlock(&g_mx);
	}
	RET(cv ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}

static void h_signal_lwcond_all(Cpu *c)
{
	Obj *cv;
	lock_spin(&g_lock);
	cv = obj_by_work(A0, OBJ_LWCOND);
	pthread_mutex_unlock(&g_lock);
	if (cv) {
		lock_spin(&g_mx);
		pthread_cond_broadcast(&cv->cond);
		pthread_mutex_unlock(&g_mx);
	}
	RET(cv ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}

static void h_delete_lwcond(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_work(A0, OBJ_LWCOND);
	if (o)
		o->kind = OBJ_FREE;
	pthread_mutex_unlock(&g_lock);
	RET(0);
}

/* ---- memory blocks ---- */
/* sceKernelAllocMemBlock(name, type, size, opt) -> uid */
static void h_alloc_memblock(Cpu *c)
{
	char name[32];
	guest_name(A0, name, sizeof name);
	uint32_t type = A1, size = A2;
	/* CDRAM and physically contiguous blocks are 256 KiB aligned on the Vita; user RW 4 KiB */
	uint32_t align = (type == 0x09408060u || type == 0x0C80D060u) ? 0x40000u : 0x1000u;
	/* what the game reserves and what it uses differ: GoW's graphics blocks (75, 46, 16 MB) were touched 5, 4 and 0 MB
	 * deep through the menu and the first level. The console commits physical memory for every committed page, and
	 * committing them whole left it 12 MB (the menu never drew). Blocks over 8 MB but libc's heap get 40% committed,
	 * the rest reserved. */
	uint32_t commit = size;
	static int partial = -1;
	if (partial < 0) {
		char t[8];
		partial = gow_hle_app0_text("partial_commit.txt", t, sizeof t) ? 1 : 0;
	}
	if (partial && size > (8u << 20) && strcmp(name, "SceLibcMalloc"))
		commit = (size / 5u * 2u + 0xFFFFu) & ~0xFFFFu;
	uint32_t base = gow_guest_alloc_ex(size, align, commit);
	if (!base) {
		xsdk_log_write("vita: sceKernelAllocMemBlock(%s, 0x%08X, %u KiB) failed: guest heap full", name,
			(unsigned)type, (unsigned)(size >> 10));
		RET(SCE_KERNEL_ERROR_NO_MEMORY);
		return;
	}
	lock_spin(&g_lock);
	Obj *o = obj_new(OBJ_MEMBLOCK, name);
	o->base = base;
	o->size = size;
	pthread_mutex_unlock(&g_lock);
	xsdk_log_write("vita: memblock %-24s type 0x%08X %7u KiB at 0x%08X (uid 0x%08X), %u KiB committed", name, (unsigned)type,
		(unsigned)(size >> 10), (unsigned)base, (unsigned)o->uid, (unsigned)(commit >> 10));
	RET(o->uid);
}

/* how much of each large memory block the game has touched: its last page holding anything but zeros (fresh pages
 * are zero); the console commits what the game reserves, and the reservations outgrow its memory */
void gow_hle_memblock_usage(void)
{
	uint32_t total = 0, used_total = 0;
	for (int i = 0; i < MAX_OBJS; ++i) {
		Obj *o = &g_objs[i];
		if (o->kind != OBJ_MEMBLOCK || o->size < (1u << 20))
			continue;
		uint32_t used = 0;
		for (uint32_t off = o->size & ~0xFFFu; off > 0 && !used; off -= 0x1000u) {
			uint32_t page = o->base + off - 0x1000u;
			if (!gow_host_resident(G(page)))
				continue; /* never touched: looking would give it RAM */
			for (uint32_t w = 0; w < 0x1000u; w += 64u)
				if (RD32(page + w) | RD32(page + w + 16u) | RD32(page + w + 32u) | RD32(page + w + 48u)) {
					used = off;
					break;
				}
		}
		total += o->size >> 10;
		used_total += used >> 10;
		xsdk_log_write("vita: memblock %-16s %7u KiB, touched up to %7u KiB", o->name, (unsigned)(o->size >> 10),
			(unsigned)(used >> 10));
	}
	xsdk_log_write("vita: memblocks over 1 MiB: %u KiB, touched %u KiB", (unsigned)total, (unsigned)used_total);
}

static void h_get_memblock_base(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_uid(A0, OBJ_MEMBLOCK);
	pthread_mutex_unlock(&g_lock);
	if (!o) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	WR32(A1, o->base);
	RET(0);
}

static void h_find_memblock_by_addr(Cpu *c)
{
	uint32_t a = A0;
	lock_spin(&g_lock);
	uint32_t uid = 0x80020002u; /* not found */
	for (int i = 0; i < MAX_OBJS; ++i)
		if (g_objs[i].kind == OBJ_MEMBLOCK && a - g_objs[i].base < g_objs[i].size)
			uid = g_objs[i].uid;
	pthread_mutex_unlock(&g_lock);
	RET(uid);
}

static void h_free_memblock(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_uid(A0, OBJ_MEMBLOCK);
	uint32_t base = 0, size = 0;
	if (o) {
		o->kind = OBJ_FREE;
		base = o->base;
		size = o->size;
	}
	pthread_mutex_unlock(&g_lock);
	gow_guest_free(base, size); /* its space is used again */
	RET(o ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}

/* ---- threads ---- */
static __thread Obj *t_self;

/* ---- the Vita's scheduling, for FIOS ----
 * The Vita doesn't preempt a thread for another of its priority: FIOS's threads (SceFiosCallback, SceFiosIO, ...) take
 * its locks in orders that would deadlock if two of them ran at once, and on the Vita they never do. On the console
 * they did (SceFiosCallback held SceFiosChunk and waited for a SceFiosScheduler that SceFiosIO held, waiting for
 * SceFiosChunk: the game stopped before its first frame). They run one at a time here: each holds g_fios_turn while it
 * runs and lets it go only where it blocks on another thread (a lock taken by another, a condition, a sleep, a wait).
 * A file read keeps it: it ends by itself, and giving the turn back there let the deadlock above happen again. */
/* The turn goes first to a thread named when it's given back (gow_hle_block_begin_for), while that thread waits for
 * it: the owner of the lock the giving thread waits for, so that owner runs next and lets it go, and no third thread
 * comes in between to take another lock (it did: SceFiosIO took SceFiosScheduler while SceFiosCallback, holding
 * SceFiosChunk, had stepped aside for a moment, and the two then waited for each other). */
static pthread_mutex_t g_turn_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_turn_cv = PTHREAD_COND_INITIALIZER;
static uint32_t g_turn_holder, g_turn_prefer; /* mutex ids (mutex_self), 0 none */
static uint8_t g_turn_waiting[256];
static __thread int t_fios_out; /* nested blocks: the turn is given back once */

static void turn_take(void)
{
	uint32_t me = mutex_self();
	lock_note('+', 0);
	pthread_mutex_lock(&g_turn_mx);
	if (me < 256u)
		g_turn_waiting[me] = 1;
	while (g_turn_holder || (g_turn_prefer && g_turn_prefer != me && g_turn_prefer < 256u && g_turn_waiting[g_turn_prefer]))
		pthread_cond_wait(&g_turn_cv, &g_turn_mx);
	if (me < 256u)
		g_turn_waiting[me] = 0;
	g_turn_holder = me;
	if (g_turn_prefer == me)
		g_turn_prefer = 0;
	pthread_mutex_unlock(&g_turn_mx);
}

static void turn_give(uint32_t prefer)
{
	lock_note('-', prefer);
	pthread_mutex_lock(&g_turn_mx);
	g_turn_holder = 0;
	if (prefer && prefer != mutex_self())
		g_turn_prefer = prefer;
	pthread_cond_broadcast(&g_turn_cv);
	pthread_mutex_unlock(&g_turn_mx);
}

/* the turn given back, to go to the thread prefer (0: any) first */
/* the main thread's time blocked (waits for other threads, sleeps): the debug overlay's figure of the game's own
 * work is its frame less this */
static __thread int t_main_depth;
static __thread uint64_t t_main_since;
static volatile uint64_t g_main_wait_ns;
uint64_t gow_hle_main_wait_ns(void) { return g_main_wait_ns; }
/* the same of the game's Render thread, which makes every GXM call (the draw path is its time) */
static volatile uint64_t g_render_wait_ns;
uint64_t gow_hle_render_wait_ns(void) { return g_render_wait_ns; }
static __thread int t_is_render = -1;
/* and of its Particle Thread, which the main thread waits for each frame (5 ms on average in a long console session,
 * 15 in one frame in ten): its busy time a frame in the log's times */
static volatile uint64_t g_particle_wait_ns;
uint64_t gow_hle_particle_wait_ns(void) { return g_particle_wait_ns; }
static bool is_render(void)
{
	if (t_is_render < 0)
		t_is_render = !t_self ? 0 : !strcmp(t_self->name, "Render") ? 1 : !strncmp(t_self->name, "Particle", 8) ? 2 : 0;
	return t_is_render > 0;
}
static uint64_t wait_clock_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* where a wait of the main or Render thread began (the runtime's code that called in): a long one is logged with it,
 * for the frames that stall for 100-250 ms with both threads waiting (an address: addr2line on the ELF names it) */
static __thread void *t_wait_from;
static void gow_hle_block_begin_from(uint32_t prefer, void *from)
{
	if ((!t_self || is_render()) && !t_fios && t_main_depth++ == 0) {
		t_main_since = wait_clock_ns();
		t_wait_from = from;
	}
	if (t_fios && t_fios_out++ == 0)
		turn_give(prefer);
}

void gow_hle_block_begin(void) { gow_hle_block_begin_from(0, __builtin_return_address(0)); }

/* (17 December) where the Particle Thread is quickest, measured as the game runs. It shares core 2 (hardware thread 4)
 * with sound, movies and the texture worker (5); in God of War II's console log, frames whose particles took over 8 ms
 * had the main thread waiting twice as long for them (8.2 against 4.4 ms) and ran at 29.6 fps against 36. Core 1's
 * second thread (3) has only files and saves beside Render (10 ms a frame). Where the particles are busy over a
 * fifth of the time, now and then 2 seconds where they are (a), 2 on the other (b) and 2 where they were again: b is
 * kept when its busy share is 10% under both a's, and a scene that changed meanwhile (the a's 15% apart) says nothing.
 * The draw thread doesn't try the place the particles hold (gow_hle_particle_hw). particle_thread.txt beside the XEX
 * with 3 or 4 in it fixes the place. */
static volatile uint32_t g_particle_hw = 4u;
uint32_t gow_hle_particle_hw(void) { return __atomic_load_n(&g_particle_hw, __ATOMIC_RELAXED); }
#if defined(__PPC__) || defined(__powerpc__)
extern uint32_t gow_gxm_draw_hw(void);
static void particle_tune(uint64_t now)
{
	enum { WINDOW = 2000000000u };
	static int fixed = -1;
	static uint64_t start, waited0, next;
	static unsigned step, pause_s = 10u;
	static float share[3];
	static uint32_t home = 4u, other;
	if (fixed < 0) {
		FILE *f = fopen("particle_thread.txt", "rb");
		fixed = 0;
		if (f) {
			int c = fgetc(f);
			fclose(f);
			if (c == '3' || c == '4') {
				fixed = 1;
				home = (uint32_t)(c - '0');
				__atomic_store_n(&g_particle_hw, home, __ATOMIC_RELAXED);
				xsdk_thread_move(home);
				xsdk_log_write("vita: thread Particle Thread on hardware thread %u (particle_thread.txt)", (unsigned)home);
			}
		}
	}
	if (fixed)
		return;
	uint64_t waited = __atomic_load_n(&g_particle_wait_ns, __ATOMIC_RELAXED);
	if (!start || now < start) {
		start = now;
		waited0 = waited;
		return;
	}
	if (now - start < WINDOW)
		return;
	float busy = 1.f - (float)(waited - waited0) / (float)(now - start);
	busy = busy < 0.f ? 0.f : busy;
	start = now;
	waited0 = waited;
	if (!step) {
		if (busy < 0.2f || now < next)
			return;
		other = home == 4u ? 3u : 4u;
		if (gow_gxm_draw_hw() == other) {
			next = now + 10000000000ull;
			return;
		}
		step = 1; /* the next window is a's */
		return;
	}
	share[step - 1u] = busy;
	if (step == 1u) {
		step = 2;
		__atomic_store_n(&g_particle_hw, other, __ATOMIC_RELAXED);
		xsdk_thread_move(other);
		return;
	}
	if (step == 2u) {
		step = 3;
		__atomic_store_n(&g_particle_hw, home, __ATOMIC_RELAXED);
		xsdk_thread_move(home);
		return;
	}
	step = 0;
	float a0 = share[0], b = share[1], a1 = share[2];
	bool same = fabsf(a0 - a1) < 0.15f * a0, better = same && b < 0.9f * fminf(a0, a1);
	static unsigned said;
	if (said++ < 40u)
		xsdk_log_write("vita: particles on %u: busy %.0f%% and %.0f%% of the time, on %u: %.0f%%: %s", (unsigned)home,
			a0 * 100.f, a1 * 100.f, (unsigned)other, b * 100.f, !same ? "the scene changed" : better ? "moved" : "stays");
	if (better) {
		home = other;
		__atomic_store_n(&g_particle_hw, home, __ATOMIC_RELAXED);
		xsdk_thread_move(home);
	}
	if (same)
		pause_s = better ? 10u : pause_s < 120u ? pause_s * 2u : 120u;
	next = now + pause_s * 1000000000ull;
}
#endif

void gow_hle_block_end(void)
{
	if ((!t_self || is_render()) && !t_fios && t_main_depth > 0 && --t_main_depth == 0) {
		uint64_t waited = wait_clock_ns() - t_main_since;
		if (t_is_render == 2) {
			__atomic_add_fetch(&g_particle_wait_ns, waited, __ATOMIC_RELAXED);
			waited = 0; /* (it waits for its work: no long-wait lines) */
#if defined(__PPC__) || defined(__powerpc__)
			particle_tune(wait_clock_ns());
#endif
		} else if (t_self)
			g_render_wait_ns += waited;
		else
			g_main_wait_ns += waited;
		static volatile uint32_t long_waits;
		if (waited > 40000000u && __atomic_add_fetch(&long_waits, 1u, __ATOMIC_RELAXED) <= 300u)
			xsdk_log_write("gow: long wait: %s %.1f ms from %p", t_self ? "Render" : "main",
				(double)waited / 1e6, t_wait_from);
	}
	if (t_fios && --t_fios_out == 0)
		turn_take();
}

/* the calling thread's name (the game's), for traces */
const char *gow_hle_thread_name(void) { return t_self ? t_self->name : "main"; }
static __thread uint32_t t_tls_keys; /* guest area for sceKernelGetTLSAddr */

static void *thread_main(void *arg)
{
	Obj *o = arg;
	t_self = o;
#if defined(__PPC__) || defined(__powerpc__)
	{
		/* xsdk starts a thread on its creator's hardware thread: every game thread would share one of the console's
		 * six. Placed by what they do, the three heavy ones on a core each (two busy threads on one core get half a
		 * core each, xsdk's docs/HARDWARE.md): the game's main thread has core 0 (hardware thread 0, source/main.c),
		 * Render, which draws, core 1, the particles core 2. They went round threads 1 to 5 before, which put the
		 * particles beside the main thread. The light ones share those cores' second threads: files and saves 3, sound
		 * and movies 5. A file old_cores.txt beside the XEX places them as before, to compare. */
		static const struct { const char *start; uint32_t hw; } place[] = {{"Render", 2u}, {"Particle", 4u},
			{"SceFios", 3u}, {"Auto", 3u}, {"Trophy", 3u}, {"audio", 5u}, {"SndStream", 5u}, {"RADSS", 5u}, {"Bink", 5u}};
		static int old_way = -1;
		if (old_way < 0) {
			FILE *f = fopen("old_cores.txt", "rb");
			old_way = f != 0;
			if (f)
				fclose(f);
		}
		static uint32_t next_hw;
		uint32_t hw = 3u + 2u * (__atomic_load_n(&next_hw, __ATOMIC_RELAXED) & 1u);
		bool known = false;
		for (size_t i = 0; i < sizeof place / sizeof place[0] && !old_way && !known; ++i)
			if (!strncmp(o->name, place[i].start, strlen(place[i].start))) {
				hw = place[i].hw;
				known = true;
			}
		if (!known) {
			uint32_t n = __atomic_fetch_add(&next_hw, 1u, __ATOMIC_RELAXED);
			hw = old_way ? 1u + n % 5u : 3u + 2u * (n & 1u);
		}
		xsdk_log_write("vita: thread %s on hardware thread %u%s", o->name, (unsigned)hw, old_way ? " (old_cores.txt)" : "");
		xsdk_thread_move(hw);
	}
#endif
	if (!strncmp(o->name, "SceFios", 7)) {
		t_fios = true;
		turn_take();
	}
	recomp_tpidruro = gow_vita_tls_block();
	Cpu c;
	memset(&c, 0, sizeof c);
	c.r[0] = o->exit_status; /* (the argument size, set by StartThread) */
	c.r[1] = o->base;        /* (the argument copy) */
	c.r[13] = o->base ? (o->base & ~7u) : (o->stack + o->stack_size - 16u);
	c.r[14] = 0xfffffffeu;
	c.fpscr = 0x03000000u;
	gow_fp_mode();
	jmp_buf unwind;
	*gow_vita_unwind_slot() = &unwind;
	int how = setjmp(unwind);
	if (how == 0) {
		GuestFnQ f = recomp_lookup(o->entry & ~1u);
		if (!f)
			gow_vita_stop("thread %s entry 0x%08X is not recompiled code", o->name, (unsigned)o->entry);
		gow_call_q(&c, f);
		o->exit_status = c.r[0];
	} else if (how == 1) {
		xsdk_log_write("vita: thread %s stopped: %s", o->name, gow_vita_stop_reason());
	}
	*gow_vita_unwind_slot() = 0;
	if (t_fios) {
		t_fios = false;
		if (!t_fios_out)
			turn_give(0);
	}
	/* the thread's own guest memory goes back to the heap */
	gow_vita_tls_free(recomp_tpidruro);
	recomp_tpidruro = 0;
	if (t_tls_keys) {
		gow_guest_free(t_tls_keys, 0x400);
		t_tls_keys = 0;
	}
	xsdk_log_write("vita: thread %s (0x%08X) ended with 0x%08X", o->name, (unsigned)o->uid, (unsigned)o->exit_status);
	lock_spin(&g_lock);
	o->finished = true;
	pthread_cond_broadcast(&o->ended);
	uint32_t stack = 0, stack_size = 0;
	if (o->delete_on_exit) {
		stack = o->stack;
		stack_size = o->stack_size;
		o->kind = OBJ_FREE;
	}
	pthread_mutex_unlock(&g_lock);
	gow_guest_free(stack, stack_size);
	return 0;
}

/* sceKernelCreateThread(name, entry, priority, stack size, attr, cpu affinity, opt) */
static void h_create_thread(Cpu *c)
{
	char name[32];
	guest_name(A0, name, sizeof name);
	uint32_t stack_size = A3 ? A3 : 0x4000u;
	uint32_t stack = gow_guest_alloc(stack_size, 4096);
	if (!stack) {
		RET(SCE_KERNEL_ERROR_NO_MEMORY);
		return;
	}
	lock_spin(&g_lock);
	Obj *o = obj_new(OBJ_THREAD, name);
	o->entry = A1;
	o->priority = A2;
	o->stack = stack;
	o->stack_size = stack_size;
	pthread_cond_init(&o->ended, 0);
	pthread_mutex_unlock(&g_lock);
#ifdef GOW_GXM_TRACE
	{
		/* host trace: what led to Bink's sound thread being started again */
		static unsigned radss;
		if (!strncmp(name, "RADSS", 5) && (++radss == 3u || radss == 60u)) {
			extern void gow_vita_ring_dump(void);
			gow_vita_ring_dump();
		}
	}
#endif
	xsdk_log_write("vita: thread %s created: entry 0x%08X prio 0x%X stack %u KiB (uid 0x%08X)", name,
		(unsigned)A1, (unsigned)A2, (unsigned)(stack_size >> 10), (unsigned)o->uid);
	RET(o->uid);
}

/* sceKernelStartThread(uid, arg size, arg pointer): the arguments are copied to the top of the thread's stack */
static void h_start_thread(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_uid(A0, OBJ_THREAD);
	pthread_mutex_unlock(&g_lock);
	if (!o) {
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	uint32_t size = A1, argp = A2;
	o->exit_status = size;
	o->base = 0;
	if (size && argp) {
		uint32_t copy = (o->stack + o->stack_size - size - 16u) & ~15u;
		for (uint32_t i = 0; i < size; ++i)
			WR8(copy + i, RD8(argp + i));
		o->base = copy;
	}
	o->started = true;
	xsdk_log_write("vita: thread %s started: %u argument bytes at 0x%08X, copy at 0x%08X", o->name, (unsigned)size,
		(unsigned)argp, (unsigned)o->base);
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 1u << 20); /* host stack: recompiled frames are large */
	/* nobody joins it (waits go by its condition): detached, its host thread is freed when it ends. Bink starts a
	 * sound thread for each movie it plays; kept, they used up X360 Mobile's thread contexts after the intro */
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	int r = pthread_create(&o->host, &attr, thread_main, o);
	pthread_attr_destroy(&attr);
	RET(r ? 0x80020003u : 0);
}

static void h_wait_thread_end(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_uid(A0, OBJ_THREAD);
	if (!o) {
		pthread_mutex_unlock(&g_lock);
		RET(SCE_KERNEL_ERROR_UNKNOWN_UID);
		return;
	}
	if (!o->finished) {
		pthread_mutex_unlock(&g_lock);
		gow_hle_block_begin();
		lock_spin(&g_lock);
		while (!o->finished)
			pthread_cond_wait(&o->ended, &g_lock);
		pthread_mutex_unlock(&g_lock);
		gow_hle_block_end();
		lock_spin(&g_lock);
	}
	uint32_t status = o->exit_status;
	pthread_mutex_unlock(&g_lock);
	if (A1)
		WR32(A1, status);
	RET(0);
}

static void h_exit_thread(Cpu *c)
{
	if (t_self)
		t_self->exit_status = A0;
	gow_vita_exit_thread(A0);
}

/* sceKernelDeleteThread(uid): a finished thread's stack goes back now, a running one's when it ends */
static void h_delete_thread(Cpu *c)
{
	lock_spin(&g_lock);
	Obj *o = obj_by_uid(A0, OBJ_THREAD);
	uint32_t stack = 0, stack_size = 0;
	if (o) {
		if (o->finished || !o->started) {
			stack = o->stack;
			stack_size = o->stack_size;
			o->kind = OBJ_FREE;
		} else {
			o->delete_on_exit = true;
		}
	}
	pthread_mutex_unlock(&g_lock);
	gow_guest_free(stack, stack_size);
	RET(o ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}

/* sceKernelExitDeleteThread(status) */
static void h_exit_delete_thread(Cpu *c)
{
	if (t_self) {
		lock_spin(&g_lock);
		t_self->delete_on_exit = true;
		pthread_mutex_unlock(&g_lock);
		t_self->exit_status = A0;
	}
	gow_vita_exit_thread(A0);
}

static void h_delay_thread(Cpu *c)
{
	uint32_t us = A0;
	gow_hle_block_begin();
#if defined(__PPC__) || defined(__powerpc__)
	xsdk_thread_sleep(us >= 1000u ? us / 1000u : (us ? 1u : 0u));
#else
	struct timespec ts = {us / 1000000u, (long)(us % 1000000u) * 1000};
	nanosleep(&ts, 0);
#endif
	gow_hle_block_end();
	RET(0);
}

static void h_get_thread_id(Cpu *c)
{
	RET(t_self ? t_self->uid : 0x40010003u);
}

/* sceKernelGetTLSAddr(key): a per-thread array of 0x100 words */
static void h_get_tls_addr(Cpu *c)
{
	if (!t_tls_keys)
		t_tls_keys = gow_guest_alloc(0x400, 16);
	RET(A0 < 0x100u ? t_tls_keys + A0 * 4u : 0);
}

/* ---- time ---- */
uint64_t gow_hle_now_us(void);
static uint64_t now_us(void) { return gow_hle_now_us(); } /* hle_sys.c's: never going back */

static void h_process_time_wide(Cpu *c)
{
	uint64_t t = now_us();
	c->r[0] = (uint32_t)t;
	c->r[1] = (uint32_t)(t >> 32);
}

static void h_process_time_low(Cpu *c)
{
	RET((uint32_t)now_us());
}

static void h_process_time(Cpu *c)
{
	if (A0)
		WR64(A0, now_us());
	RET(0);
}

static void h_libc_time(Cpu *c)
{
	uint32_t t = (uint32_t)time(0);
	if (A0)
		WR32(A0, t);
	RET(t);
}

static void h_libc_clock(Cpu *c)
{
	RET((uint32_t)now_us());
}

static void h_libc_gettimeofday(Cpu *c)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	if (A0) {
		WR32(A0, (uint32_t)ts.tv_sec);
		WR32(A0 + 4, (uint32_t)(ts.tv_nsec / 1000));
	}
	RET(0);
}

/* sceKernelLibcLocaltime_r / Gmtime_r (const time_t *, struct tm *) and Mktime (struct tm *): the guest's time_t is 32
 * bits and its struct tm nine ints (sec, min, hour, mday, mon, year, wday, yday, isdst); local time is the console's
 * clock in its own time zone (xsdk sets TZ from the console's settings at start). Localtime_r answered nothing before:
 * the game's dates (saves) came from an empty struct */
static void tm_put(uint32_t a, const struct tm *t)
{
	const int f[9] = {t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday,
		t->tm_isdst};
	for (uint32_t i = 0; i < 9u; ++i)
		WR32(a + 4u * i, (uint32_t)f[i]);
}

static void h_libc_localtime_r(Cpu *c)
{
	if (!A0 || !A1) {
		RET(0);
		return;
	}
	time_t t = (time_t)(int32_t)RD32(A0);
	struct tm out;
	if (!localtime_r(&t, &out)) {
		RET(0);
		return;
	}
	tm_put(A1, &out);
	RET(A1);
}

static void h_libc_gmtime_r(Cpu *c)
{
	if (!A0 || !A1) {
		RET(0);
		return;
	}
	time_t t = (time_t)(int32_t)RD32(A0);
	struct tm out;
	if (!gmtime_r(&t, &out)) {
		RET(0);
		return;
	}
	tm_put(A1, &out);
	RET(A1);
}

static void h_libc_mktime(Cpu *c)
{
	if (!A0) {
		RET(0xFFFFFFFFu);
		return;
	}
	struct tm t;
	memset(&t, 0, sizeof t);
	t.tm_sec = (int)RD32(A0);
	t.tm_min = (int)RD32(A0 + 4);
	t.tm_hour = (int)RD32(A0 + 8);
	t.tm_mday = (int)RD32(A0 + 12);
	t.tm_mon = (int)RD32(A0 + 16);
	t.tm_year = (int)RD32(A0 + 20);
	t.tm_isdst = (int)RD32(A0 + 32);
	time_t r = mktime(&t);
	if (r != (time_t)-1)
		tm_put(A0, &t);
	RET((uint32_t)r);
}

/* ---- guest printf ---- */
/* AAPCS variadic arguments: core registers from `next`, then the stack; 64-bit values take an even register pair or
 * an 8-aligned stack slot */
typedef struct {
	Cpu *c;
	int reg;
	uint32_t sp;
} VaArgs;

static uint32_t va32(VaArgs *a)
{
	if (a->reg < 4)
		return a->c->r[a->reg++];
	uint32_t v = RD32(a->sp);
	a->sp += 4;
	return v;
}

static uint64_t va64(VaArgs *a)
{
	if (a->reg < 4 && (a->reg & 1))
		a->reg++;
	if (a->reg < 3) {
		uint64_t v = (uint64_t)a->c->r[a->reg] | (uint64_t)a->c->r[a->reg + 1] << 32;
		a->reg += 2;
		return v;
	}
	a->reg = 4;
	a->sp = (a->sp + 7u) & ~7u;
	uint64_t v = RD64(a->sp);
	a->sp += 8;
	return v;
}

/* Formats the guest format string at `format` with the guest's variadic arguments into a host buffer. */
static size_t guest_format(char *out, size_t size, uint32_t format, VaArgs *a)
{
	size_t n = 0;
#define PUT(ch) do { if (n + 1 < size) out[n] = (ch); n++; } while (0)
	for (uint32_t p = format;; ++p) {
		char ch = (char)RD8(p);
		if (!ch)
			break;
		if (ch != '%') {
			PUT(ch);
			continue;
		}
		char spec[32];
		int sl = 0;
		spec[sl++] = '%';
		int longs = 0;
		for (;;) {
			ch = (char)RD8(++p);
			if (!ch)
				goto done;
			if (strchr("-+ #0123456789.", ch)) {
				if (sl < 24)
					spec[sl++] = ch;
				continue;
			}
			if (ch == '*') {
				sl += snprintf(spec + sl, sizeof spec - (size_t)sl, "%d", (int)va32(a));
				continue;
			}
			if (ch == 'l') {
				longs++;
				continue;
			}
			if (ch == 'h' || ch == 'z' || ch == 't' || ch == 'j')
				continue;
			break;
		}
		char tmp[512];
		int w = 0;
		spec[sl] = 0;
		switch (ch) {
		case 'd':
		case 'i':
			if (longs >= 2) {
				spec[sl++] = 'l';
				spec[sl++] = 'l';
				spec[sl++] = ch;
				spec[sl] = 0;
				w = snprintf(tmp, sizeof tmp, spec, (long long)va64(a));
			} else {
				spec[sl++] = ch;
				spec[sl] = 0;
				w = snprintf(tmp, sizeof tmp, spec, (int)va32(a));
			}
			break;
		case 'u':
		case 'x':
		case 'X':
		case 'o':
			if (longs >= 2) {
				spec[sl++] = 'l';
				spec[sl++] = 'l';
				spec[sl++] = ch;
				spec[sl] = 0;
				w = snprintf(tmp, sizeof tmp, spec, (unsigned long long)va64(a));
			} else {
				spec[sl++] = ch;
				spec[sl] = 0;
				w = snprintf(tmp, sizeof tmp, spec, (unsigned)va32(a));
			}
			break;
		case 'p':
			w = snprintf(tmp, sizeof tmp, "0x%08x", (unsigned)va32(a));
			break;
		case 'c':
			spec[sl++] = 'c';
			spec[sl] = 0;
			w = snprintf(tmp, sizeof tmp, spec, (int)va32(a));
			break;
		case 's': {
			char s[256];
			guest_name(va32(a), s, sizeof s);
			spec[sl++] = 's';
			spec[sl] = 0;
			w = snprintf(tmp, sizeof tmp, spec, s);
			break;
		}
		case 'f':
		case 'F':
		case 'e':
		case 'E':
		case 'g':
		case 'G': {
			uint64_t bits = va64(a);
			double d;
			memcpy(&d, &bits, 8);
			spec[sl++] = ch;
			spec[sl] = 0;
			w = snprintf(tmp, sizeof tmp, spec, d);
			break;
		}
		case '%':
			w = snprintf(tmp, sizeof tmp, "%%");
			break;
		default:
			w = snprintf(tmp, sizeof tmp, "%%%c", ch);
			break;
		}
		for (int i = 0; i < w && i < (int)sizeof tmp - 1; ++i)
			PUT(tmp[i]);
	}
done:
	if (size)
		out[n < size ? n : size - 1] = 0;
#undef PUT
	return n;
}

static void write_guest_string(uint32_t dst, uint32_t size, const char *s, size_t n)
{
	if (!size)
		return;
	size_t m = n < size - 1u ? n : size - 1u;
	for (size_t i = 0; i < m; ++i)
		WR8(dst + (uint32_t)i, (uint8_t)s[i]);
	WR8(dst + (uint32_t)m, 0);
}

/* sceClibSnprintf(dst, size, format, ...) / snprintf */
static void h_snprintf(Cpu *c)
{
	char buf[2048];
	VaArgs a = {c, 3, c->r[13]};
	size_t n = guest_format(buf, sizeof buf, A2, &a);
	write_guest_string(A0, A1, buf, n);
	RET(n);
}

/* sprintf(dst, format, ...) */
static void h_sprintf(Cpu *c)
{
	char buf[2048];
	VaArgs a = {c, 2, c->r[13]};
	size_t n = guest_format(buf, sizeof buf, A1, &a);
	write_guest_string(A0, 0xFFFFFFFFu, buf, n);
	RET(n);
}

void gow_hle_audio_no_voice(void); /* hle_ngs.c: what holds the voices */
static void log_guest_text(const char *who, const char *text)
{
	size_t n = strlen(text);
	while (n && (text[n - 1] == '\n' || text[n - 1] == '\r'))
		n--;
	xsdk_log_write("vita: [%s] %.*s", who, (int)n, text);
	if (strstr(text, "Could not allocate voice"))
		gow_hle_audio_no_voice();
}

/* sceClibPrintf(format, ...) / printf */
static void h_printf(Cpu *c)
{
	char buf[2048];
	VaArgs a = {c, 1, c->r[13]};
	size_t n = guest_format(buf, sizeof buf, A0, &a);
	log_guest_text("printf", buf);
	RET(n);
}

/* ---- standard I/O handles ---- */
static void h_get_stdin(Cpu *c) { RET(0x10000000u); }
static void h_get_stdout(Cpu *c) { RET(0x10000001u); }
static void h_get_stderr(Cpu *c) { RET(0x10000002u); }

/* sceIoWrite(fd, buf, size): stdout/stderr go to the log */
bool gow_hle_io_write_file(Cpu *c);

static void h_io_write(Cpu *c)
{
	uint32_t fd = A0, buf = A1, size = A2;
	if (gow_hle_io_write_file(c))
		return;
	if (fd == 0x10000001u || fd == 0x10000002u) {
		char text[1024];
		uint32_t m = size < sizeof text - 1u ? size : (uint32_t)sizeof text - 1u;
		for (uint32_t i = 0; i < m; ++i)
			text[i] = (char)RD8(buf + i);
		text[m] = 0;
		log_guest_text(fd == 0x10000001u ? "stdout" : "stderr", text);
		/* the console stopped as the game read its sound bank: every call after it logged, a few thousand */
		if (strstr(text, "SFX_Common.bnk") && !g_trace_calls)
			g_trace_calls = 4000u;
		RET(size);
		return;
	}
	xsdk_log_write("vita: sceIoWrite to fd 0x%08X (%u bytes) ignored", (unsigned)fd, (unsigned)size);
	RET(size);
}

/* ---- process ---- */
static void h_exit_process(Cpu *c)
{
	gow_vita_stop("the guest called sceKernelExitProcess(0x%X)", (unsigned)A0);
}

static void h_stack_chk_fail(Cpu *c)
{
	gow_vita_stop("__stack_chk_fail (lr 0x%08X)", (unsigned)c->r[14]);
}

static void h_abort_handler(Cpu *c)
{
	gow_vita_stop("the guest aborted (sceKernelCallAbortHandler, lr 0x%08X)", (unsigned)c->r[14]);
}

static void h_ok(Cpu *c)
{
	RET(0);
}

const GowHleEntry gow_hle_thread[] = {
	{"sceKernelCreateMutex", h_create_mutex},
	{"sceKernelLockMutex", h_lock_mutex},
	{"sceKernelTryLockMutex", h_trylock_mutex},
	{"sceKernelUnlockMutex", h_unlock_mutex},
	{"sceKernelDeleteMutex", h_delete_mutex},
	{"sceKernelPowerTick", h_power_tick},
	{"sceKernelCreateLwMutex", h_create_lwmutex},
	{"sceKernelLockLwMutex", h_lock_lwmutex},
	{"sceKernelTryLockLwMutex", h_trylock_lwmutex},
	{"sceKernelUnlockLwMutex", h_unlock_lwmutex},
	{"sceKernelUnlockLwMutex2", h_unlock_lwmutex},
	{"sceKernelDeleteLwMutex", h_delete_lwmutex},
	{"sceKernelCreateLwCond", h_create_lwcond},
	{"sceKernelWaitLwCond", h_wait_lwcond},
	{"sceKernelSignalLwCond", h_signal_lwcond},
	{"sceKernelSignalLwCondAll", h_signal_lwcond_all},
	{"sceKernelDeleteLwCond", h_delete_lwcond},
	{"sceKernelAllocMemBlock", h_alloc_memblock},
	{"sceKernelGetMemBlockBase", h_get_memblock_base},
	{"sceKernelFindMemBlockByAddr", h_find_memblock_by_addr},
	{"sceKernelFreeMemBlock", h_free_memblock},
	{"sceKernelCreateThread", h_create_thread},
	{"sceKernelStartThread", h_start_thread},
	{"sceKernelWaitThreadEnd", h_wait_thread_end},
	{"sceKernelExitThread", h_exit_thread},
	{"sceKernelExitDeleteThread", h_exit_delete_thread},
	{"sceKernelDeleteThread", h_delete_thread},
	{"sceKernelDelayThread", h_delay_thread},
	{"sceKernelGetThreadId", h_get_thread_id},
	{"sceKernelGetTLSAddr", h_get_tls_addr},
	{"sceKernelGetProcessTimeWide", h_process_time_wide},
	{"sceKernelGetProcessTimeLow", h_process_time_low},
	{"sceKernelGetProcessTime", h_process_time},
	{"sceKernelLibcTime", h_libc_time},
	{"sceKernelLibcClock", h_libc_clock},
	{"sceKernelLibcGettimeofday", h_libc_gettimeofday},
	{"sceKernelLibcLocaltime_r", h_libc_localtime_r},
	{"sceKernelLibcGmtime_r", h_libc_gmtime_r},
	{"sceKernelLibcMktime", h_libc_mktime},
	{"sceClibSnprintf", h_snprintf},
	{"snprintf", h_snprintf},
	{"sprintf", h_sprintf},
	{"sceClibPrintf", h_printf},
	{"printf", h_printf},
	{"sceKernelGetStdin", h_get_stdin},
	{"sceKernelGetStdout", h_get_stdout},
	{"sceKernelGetStderr", h_get_stderr},
	{"sceIoWrite", h_io_write},
	{"sceKernelExitProcess", h_exit_process},
	{"__stack_chk_fail", h_stack_chk_fail},
	{"sceKernelCallAbortHandler", h_abort_handler},
	{"sceKernelRegisterThreadEventHandler", h_ok},
	{"sceKernelUnregisterThreadEventHandler", h_ok},
	{0, 0},
};

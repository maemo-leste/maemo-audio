#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <spa/support/loop.h>
#include <spa/utils/string.h>

#include "maemo-vol-state.h"

/* The two pointers the module handed over. Process-wide on purpose: there is
 * one volume state and it belongs to the module, not to any one node, and the
 * factory needs them before any node exists to carry them. */

static inline uint32_t f2b(float f)
{
	uint32_t bits;
	memcpy(&bits, &f, sizeof(bits));
	return bits;
}

static inline uint64_t pack(float duck, bool abs_active, uint32_t generation)
{
	uint32_t bits;
	memcpy(&bits, &duck, sizeof(bits));

	return ((uint64_t) bits << 32) |
		(abs_active ? (1u << 31) : 0u) |
		(generation & MAEMO_VOL_GEN_MASK);
}

void maemo_vol_state_init(struct maemo_vol_state *s)
{
	/* Duck at unity, not absolute: this is the state of a mixer with
	 * nothing playing, and it must be a value the module then changes
	 * rather than a blank someone has to remember to fill in. */
	atomic_store_explicit(&s->pub, pack(1.0f, false, 0), memory_order_release);
	atomic_init(&s->aux, f2b(1.0f));
	atomic_init(&s->arm_seq, 0u);
	/* The triple is not atomic as a group, the sequence above is what makes it
	 * safe to read as one; each field is atomic on its own so that reading
	 * one concurrently with a write is a defined action rather than a data
	 * race. It still has to start empty, because a state that was never armed
	 * must not hand out whatever the allocator left behind. */
	atomic_init(&s->arm.loop, NULL);
	atomic_init(&s->arm.fn, NULL);
	atomic_init(&s->arm.data, NULL);
	atomic_init(&s->timing, 0);
	atomic_init(&s->abs_data, 0u);
	atomic_init(&s->reassert, 0u);
	for (unsigned i = 0; i < MAEMO_ABS_PEERS; i++)
		atomic_init(&s->abs_peers[i], 0u);
}

void maemo_vol_state_set_aux(struct maemo_vol_state *s, float g)
{
	atomic_store_explicit(&s->aux, f2b(g), memory_order_release);
}

float maemo_vol_state_aux(const struct maemo_vol_state *s)
{
	uint32_t bits = atomic_load_explicit(&s->aux, memory_order_acquire);
	float f;

	memcpy(&f, &bits, sizeof(f));
	return f;
}

void maemo_vol_state_abs_data(struct maemo_vol_state *s)
{
	atomic_store_explicit(&s->abs_data, 1u, memory_order_relaxed);
}

bool maemo_vol_state_take_abs_data(struct maemo_vol_state *s)
{
	return atomic_exchange_explicit(&s->abs_data, 0u, memory_order_relaxed) != 0;
}

void maemo_vol_state_reassert(struct maemo_vol_state *s)
{
	atomic_store_explicit(&s->reassert, 1u, memory_order_release);
}

bool maemo_vol_state_take_reassert(struct maemo_vol_state *s)
{
	return atomic_exchange_explicit(&s->reassert, 0u, memory_order_acquire) != 0;
}

void maemo_vol_state_abs_peer_add(struct maemo_vol_state *s, uint32_t peer_id)
{
	uint32_t v = peer_id + 1;
	unsigned i, free_i = MAEMO_ABS_PEERS;

	if (peer_id == UINT32_MAX)
		return;

	for (i = 0; i < MAEMO_ABS_PEERS; i++) {
		uint32_t cur = atomic_load_explicit(&s->abs_peers[i], memory_order_relaxed);
		if (cur == v)
			return;
		if (cur == 0 && free_i == MAEMO_ABS_PEERS)
			free_i = i;
	}
	if (free_i < MAEMO_ABS_PEERS)
		atomic_store_explicit(&s->abs_peers[free_i], v, memory_order_relaxed);
	/* No slot: the fact is not recorded and that peer's port flag remains
	 * the only carrier, which is the older, racier path. Thirty two
	 * simultaneous absolute streams is not a real configuration. */
}

void maemo_vol_state_abs_peer_remove(struct maemo_vol_state *s, uint32_t peer_id)
{
	uint32_t v = peer_id + 1;
	unsigned i;

	if (peer_id == UINT32_MAX)
		return;

	for (i = 0; i < MAEMO_ABS_PEERS; i++)
		if (atomic_load_explicit(&s->abs_peers[i], memory_order_relaxed) == v)
			atomic_store_explicit(&s->abs_peers[i], 0, memory_order_relaxed);
}

bool maemo_vol_state_abs_peer_has(const struct maemo_vol_state *s, uint32_t peer_id)
{
	uint32_t v = peer_id + 1;
	unsigned i;

	if (peer_id == UINT32_MAX)
		return false;

	for (i = 0; i < MAEMO_ABS_PEERS; i++)
		if (atomic_load_explicit(&((struct maemo_vol_state *) s)->abs_peers[i],
				memory_order_relaxed) == v)
			return true;
	return false;
}

void maemo_vol_state_publish(struct maemo_vol_state *s, float duck, bool abs_active)
{
	uint64_t old = atomic_load_explicit(&s->pub, memory_order_relaxed);
	uint32_t gen = (uint32_t) (old & MAEMO_VOL_GEN_MASK) + 1;

	atomic_store_explicit(&s->pub, pack(duck, abs_active, gen),
			memory_order_release);
}

uint64_t maemo_vol_state_load(const struct maemo_vol_state *s)
{
	return atomic_load_explicit(&s->pub, memory_order_acquire);
}

float maemo_vol_state_duck(uint64_t pub)
{
	uint32_t bits = (uint32_t) (pub >> 32);
	float duck;
	memcpy(&duck, &bits, sizeof(duck));
	return duck;
}

bool maemo_vol_state_abs_active(uint64_t pub)
{
	return (pub & (1u << 31)) != 0;
}

/* ---- the codec request ---- */

void maemo_vol_state_arm(struct maemo_vol_state *state,
		struct spa_loop *control_loop, maemo_vol_codec_fn fn,
		void *user_data)
{
	uint32_t seq;

	if (state == NULL)
		return;

	/* Odd while the triple is being written, even when it can be read.
	 * Disarming is the same dance with an empty triple, so a reader can
	 * never take a live function out of a half-cleared pair -- which is
	 * the window a plain store of the function first left open, because a
	 * reader that saw the old function could still see a cleared data
	 * pointer and call the module with NULL user data. */
	seq = atomic_load_explicit(&state->arm_seq, memory_order_relaxed);
	atomic_store_explicit(&state->arm_seq, seq + 1, memory_order_relaxed);
	atomic_thread_fence(memory_order_release);

	/* Relaxed on purpose: the odd sequence value written above is what tells
	 * a reader not to believe these three, and the even value written below
	 * is what tells it that it has a whole pair. */
	atomic_store_explicit(&state->arm.loop,
			fn != NULL ? control_loop : NULL, memory_order_relaxed);
	atomic_store_explicit(&state->arm.fn, fn, memory_order_relaxed);
	atomic_store_explicit(&state->arm.data,
			fn != NULL ? user_data : NULL, memory_order_relaxed);

	atomic_store_explicit(&state->arm_seq, seq + 2, memory_order_release);
}

/* Runs on the control loop. All it does is hand the pair to the module: the
 * deadline was fixed on the data loop, and re-deriving it here would inherit
 * every millisecond of whatever else the control loop was doing. */
static int arm_invoke(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	const struct maemo_vol_request *r = data;

	(void) loop; (void) async; (void) seq; (void) user_data;
	if (size != sizeof(*r) || r->fn == NULL)
		return -EINVAL;
	return r->fn(r->data, r->deadline_ns, r->raise != 0);
}

MAEMO_EXPORT void maemo_vol_state_publish_timing(struct maemo_vol_state *st,
		uint64_t delay_frames, uint32_t rate)
{
	uint64_t packed = ((delay_frames & 0xffffffffu) << 32) | rate;

	atomic_store_explicit(&st->timing, packed, memory_order_release);
}



void maemo_vol_request_codec_at(struct maemo_vol_state *state,
		bool raise, uint64_t delay_frames, uint32_t rate, uint64_t base_ns)
{
	struct maemo_vol_request r;
	struct timespec ts;
	struct spa_loop *loop = NULL;
	int (*fn)(void *, uint64_t, bool) = NULL;
	void *data = NULL;
	unsigned tries;
	bool stable = false;

	if (state == NULL)
		return;

	/* Seqlock read. A writer is rare and short, so a handful of retries is
	 * enough to say "not now" without ever waiting on it: an unarmed
	 * request is the same answer as a request that missed the window, the
	 * next cycle arms again.
	 *
	 * What the loop may believe is only what it proved stable: a triple
	 * read between two unequal sequence values can be any mixture of the
	 * old and the new arm, and the mixture that hurts is a live function
	 * with a NULL data pointer, which is a codec request aimed at no
	 * output. So the stability is recorded and the triple is refused
	 * unless some try ended in the break. */
	for (tries = 0; tries < 8; tries++) {
		uint32_t s1 = atomic_load_explicit(&state->arm_seq,
				memory_order_acquire);
		if (s1 & 1u)
			continue;
		fn = atomic_load_explicit(&state->arm.fn, memory_order_relaxed);
		loop = atomic_load_explicit(&state->arm.loop, memory_order_relaxed);
		data = atomic_load_explicit(&state->arm.data, memory_order_relaxed);
		atomic_thread_fence(memory_order_acquire);
		if (atomic_load_explicit(&state->arm_seq, memory_order_relaxed) != s1)
			continue;
		stable = true;
		break;
	}
	if (!stable || loop == NULL || fn == NULL || data == NULL)
		return;

	if (base_ns == 0)
		clock_gettime(CLOCK_MONOTONIC, &ts);
	else
		/* The driver's instant, not ours: the distance and this stamp
		 * were taken from the same hardware read, so their sum is the
		 * arrival of the frame at the write position and contains no
		 * moment of ours at all. */
		(void) (ts.tv_sec = (time_t)(base_ns / 1000000000ull),
			ts.tv_nsec = (long)(base_ns % 1000000000ull));

	r.deadline_ns = (uint64_t) ts.tv_sec * 1000000000u + ts.tv_nsec +
		(rate ? delay_frames * 1000000000ull / rate : 0);
	r.raise = raise ? 1 : 0;
	r.fn = fn;
	r.data = data;

	/* Copied by value into the invoke queue: nothing is allocated on the
	 * data loop and nothing has to outlive the call. */
	spa_loop_invoke(loop, arm_invoke, 0, &r, sizeof(r), false, NULL);
}

/* ---- per-port data ---- */

struct maemo_port_data *maemo_port_data_new(uint32_t peer_id)
{
	struct maemo_port_data *d = calloc(1, sizeof(*d));

	if (d == NULL)
		return NULL;
	atomic_init(&d->flags, 0);
	atomic_init(&d->refs, 1);
	d->peer_id = peer_id;
	return d;
}

struct maemo_port_data *maemo_port_data_ref(struct maemo_port_data *d)
{
	if (d != NULL)
		atomic_fetch_add_explicit(&d->refs, 1, memory_order_relaxed);
	return d;
}

void maemo_port_data_unref(struct maemo_port_data *d)
{
	if (d == NULL)
		return;
	if (atomic_fetch_sub_explicit(&d->refs, 1, memory_order_acq_rel) == 1)
		free(d);
}

void maemo_port_data_set(struct maemo_port_data *d, uint32_t flag, bool on)
{
	uint32_t want = on ? (atomic_load_explicit(&d->flags, memory_order_relaxed) | flag)
		: (atomic_load_explicit(&d->flags, memory_order_relaxed) & ~flag);

	/* Single writer per flag in practice -- only the module sets these --
	 * so a plain store of the recomputed word is enough. If a second
	 * writer ever appears this becomes a compare-exchange loop, not a
	 * lock. */
	atomic_store_explicit(&d->flags, want, memory_order_release);
}

bool maemo_port_data_test(const struct maemo_port_data *d, uint32_t flag)
{
	return (atomic_load_explicit(&d->flags, memory_order_acquire) & flag) != 0;
}

/* The gain a port gets while the window is open.
 *
 * A port the module has not named as a stream is unity -- it may be a handle
 * on the sink side, or a peer the graph could not place yet -- so the duck is
 * opt-in and an unfound mark is heard as a stream that is not ducked. That is
 * what a re-linked port stays until it is found, which is why the module asks
 * again (see retry_peers()). The absolute stream itself is unity too: the
 * hardware carries it.
 */
float maemo_input_gain(uint32_t chan, const struct maemo_port_data *d,
		uint64_t pub, bool cycle_abs)
{
	if (chan != SPA_ID_INVALID)
		return 1.0f;
	if (!cycle_abs && !maemo_vol_state_abs_active(pub))
		return 1.0f;
	if (d == NULL || !maemo_port_data_test(d, MAEMO_PORT_STREAM))
		return 1.0f;
	if (maemo_port_data_test(d, MAEMO_PORT_ABSOLUTE))
		return 1.0f;
	return maemo_vol_state_duck(pub);
}

/* ---- hand-over ---- */

void maemo_vol_state_attach(struct maemo_vol_state *state,
		maemo_vol_port_cb published, void *user_data)
{
	if (state == NULL)
		return;
	state->published = published;
	state->published_data = user_data;
}

/* There is no registry of states to look up.
 *
 * A mixer instance used to find its state by a name the module had put in the
 * node's properties, and an instance the core created for a port of a node we
 * do not own had no such name, so it fell back to the last state attached and
 * applied one output's level to another output's streams. The state is handed
 * over by pointer instead, on a port of the node that owns the mixer; see
 * MAEMO_PARAM_STATE in maemo-vol-state.h.
 */


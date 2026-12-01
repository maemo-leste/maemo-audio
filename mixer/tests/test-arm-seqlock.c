/* Does the arm seqlock ever hand out a half-written triple?
 *
 * The reader of the arm triple runs where a mix is being built and cannot
 * wait, so it retries a bounded number of times and then has to refuse.
 * Refusing is harmless -- an unarmed request and a request that missed its
 * window are the same answer, and the next cycle arms again. Using a mixture
 * of the old and the new arm is not: the mixture that hurts is a live function
 * with a NULL data pointer, which is a codec raise aimed at no output, and a
 * raise with no output to release it is a click that stays.
 *
 * So this hammers one writer arming and disarming against one reader asking,
 * and counts every callback that arrived without the data pointer it should
 * have carried. It also checks the two refusals: unarmed, and armed with a
 * function but nothing to hand it.
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>
#include <pthread.h>

#include <spa/support/loop.h>
#include <spa/utils/type.h>

#include "maemo-vol-state.h"

static struct maemo_vol_state state;
static struct spa_loop loop;

static _Atomic unsigned long calls;
static _Atomic unsigned long bad;
static _Atomic bool stop;

static int marker;	/* whatever a correct arm is supposed to carry back */

static int codec_cb(void *data, uint64_t deadline_ns, bool raise)
{
	(void) deadline_ns;
	(void) raise;
	atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed);
	if (data != &marker)
		atomic_fetch_add_explicit(&bad, 1, memory_order_relaxed);
	return 0;
}

/* A loop that is already here: run the request now, the way a loop invoked
 * from its own thread would, because the point is what the request carried. */
static int fake_invoke(void *object, spa_invoke_func_t func, uint32_t seq,
		const void *data, size_t size, bool block, void *user_data)
{
	(void) object;
	(void) seq;
	(void) block;
	return func(&loop, false, 0, data, size, user_data);
}

static const struct spa_loop_methods methods = {
	.version = SPA_VERSION_LOOP_METHODS,
	.invoke = fake_invoke,
};

static struct spa_loop loop = {
	.iface = {
		.type = SPA_TYPE_INTERFACE_Loop,
		.version = SPA_VERSION_LOOP,
		.cb = { .funcs = &methods, .data = &loop },
	},
};

static void *writer(void *d)
{
	(void) d;
	while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
		maemo_vol_state_arm(&state, &loop, codec_cb, &marker);
		maemo_vol_state_arm(&state, NULL, NULL, NULL);
	}
	return NULL;
}

static void *reader(void *d)
{
	(void) d;
	while (!atomic_load_explicit(&stop, memory_order_relaxed))
		maemo_vol_request_codec_at(&state, true, 480, 48000, 0);
	return NULL;
}

static void spin(unsigned seconds)
{
	struct timespec ts = { .tv_sec = seconds, .tv_nsec = 0 };
	nanosleep(&ts, NULL);
}

int main(void)
{
	pthread_t w, r;
	unsigned long seen;

	maemo_vol_state_init(&state);

	/* Unarmed: nothing may be called at all. */
	maemo_vol_request_codec_at(&state, true, 480, 48000, 0);
	if (atomic_load(&calls) != 0) {
		fprintf(stderr, "unarmed state delivered %lu requests\n",
				atomic_load(&calls));
		return 1;
	}

	/* Armed with a function and no data: refused, not delivered. */
	maemo_vol_state_arm(&state, &loop, codec_cb, NULL);
	maemo_vol_request_codec_at(&state, true, 480, 48000, 0);
	if (atomic_load(&calls) != 0) {
		fprintf(stderr, "a NULL-data arm was delivered\n");
		return 1;
	}

	/* Now the race. */
	maemo_vol_state_arm(&state, &loop, codec_cb, &marker);
	atomic_store(&stop, false);
	pthread_create(&w, NULL, writer, NULL);
	pthread_create(&r, NULL, reader, NULL);
	spin(2);
	atomic_store(&stop, true);
	pthread_join(w, NULL);
	pthread_join(r, NULL);

	seen = atomic_load(&calls);
	fprintf(stderr, "calls=%lu bad=%lu\n", seen, atomic_load(&bad));
	if (seen == 0) {
		fprintf(stderr, "the reader never got through\n");
		return 1;
	}
	if (atomic_load(&bad) != 0) {
		fprintf(stderr, "torn arm delivered to the wrong output\n");
		return 1;
	}

	/* And it must go quiet again once disarmed. */
	maemo_vol_state_arm(&state, NULL, NULL, NULL);
	seen = atomic_load(&calls);
	maemo_vol_request_codec_at(&state, true, 480, 48000, 0);
	if (atomic_load(&calls) != seen) {
		fprintf(stderr, "a disarmed state still delivers\n");
		return 1;
	}

	printf("arm seqlock held\n");
	return 0;
}

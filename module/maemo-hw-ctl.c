/* maemo mixer module, the hardware level path.
 *
 * The queue of level changes the mixer asked for, the thread that delivers
 * them on time, the ALSA control it writes, and the route parameter that
 * carries the level to the card. One of these per output.
 *
 * SPDX-License-Identifier: MIT
 */

#include "maemo-mix-internal.h"

/* What crosses to the data loop. The step is computed on the control
 * loop, from the ladder and the element's dB scale, so the realtime
 * callback holds an integer and writes it: no libm, no map, no ladder on
 * the timing path. The amplitude rides along only so the control loop can
 * account for what was written. */
struct rt_cmd {
	uint64_t deadline_ns;
	long step;
	float amp;
};
/* What comes back from the realtime write: the level that went out and the
 * moment it went out. Everything measured on the realtime thread for
 * reporting only was removed; re-add it as its own struct if the codec
 * timing ever needs measuring again. */
struct rt_done {
	uint32_t out_id;
	uint32_t queue_empty;
	uint64_t now_ns;
	long step;
	float amp;
};

/* The level the codec just wrote, mirrored into the sink's route on the
 * control loop. Named by id for the same reason as the hold request: the
 * request is deferred and the output may be gone by the time it lands. */
struct route_mirror {
	uint32_t out_id;
	float amp;
};

/* Defined below with the other hand-overs; the realtime expiry needs it too,
 * because a device with no control element is written through its route and
 * that is main-loop work whoever met the deadline. */
static int route_write_cb(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data);
uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000u + ts.tv_nsec;
}
/* Open the mixer and resolve the element.
 *
 * The name arrives the way the device announced it, `name,index`, which is
 * the simple layer's own vocabulary, an element being what the mixer calls
 * a group of controls and the index separating two of them that share a
 * name. Nothing here reconstructs a raw control name: the write goes
 * through the same layer the name came from, so there is nothing to put
 * back or guess at, and the dB scale comes from the same handle, which is
 * why this does not need a second one.
 *
 * All of this blocks, so it runs once on the control loop and the handle
 * is only ever used from the codec loop afterwards, and a rebind quiesces
 * that thread before closing. */
int rt_ctl_open(struct output *out, const char *card, const char *elem)
{
	snd_mixer_selem_id_t *sid;
	char name[128];
	long index = 0;
	int res;

	if (card == NULL || elem == NULL)
		return -EINVAL;

	/* Split the index off the announced spelling. The quoted form is
	 * accepted too, since that is how the mixer layer spells an indexed
	 * element internally and an older announcer used it. */
	snprintf(name, sizeof(name), "%s", elem);
	{
		char *comma = strrchr(name, ',');
		if (comma != NULL) {
			*comma = '\0';
			index = strtol(comma + 1, NULL, 10);
		}
		if (name[0] == '\'' || name[0] == '"') {
			char q = name[0];
			char *close = strchr(name + 1, q);
			if (close != NULL)
				*close = '\0';
			memmove(name, name + 1, strlen(name));
		}
	}

	if ((res = snd_mixer_open(&out->codec.ctl.mixer, 0)) < 0) {
		pw_log_warn("rt control: could not open '%s': %s", card, snd_strerror(res));
		out->codec.ctl.mixer = NULL;
		return -EIO;
	}
	snd_mixer_selem_register(out->codec.ctl.mixer, NULL, NULL);

	if ((res = snd_mixer_attach(out->codec.ctl.mixer, card)) < 0) {
		pw_log_warn("rt control: could not attach '%s': %s", card, snd_strerror(res));
		snd_mixer_close(out->codec.ctl.mixer);
		out->codec.ctl.mixer = NULL;
		return -EIO;
	}
	snd_mixer_load(out->codec.ctl.mixer);

	snd_mixer_selem_id_alloca(&sid);
	snd_mixer_selem_id_set_name(sid, name);
	snd_mixer_selem_id_set_index(sid, (unsigned int) index);
	out->codec.ctl.elem = snd_mixer_find_selem(out->codec.ctl.mixer, sid);

	if (out->codec.ctl.elem == NULL) {
		pw_log_warn("rt control: no element '%s' index %ld on '%s'",
				name, index, card);
		snd_mixer_close(out->codec.ctl.mixer);
		out->codec.ctl.mixer = NULL;
		return -ENOENT;
	}

	/* A switch or an enum is not a volume however it is named, and
	 * writing one as though it were is how a codec ends up quietly
	 * wrong, or loudly muted. */
	if (!snd_mixer_selem_has_playback_volume(out->codec.ctl.elem)) {
		pw_log_warn("rt control: '%s' has no playback volume; refusing it", name);
		snd_mixer_close(out->codec.ctl.mixer);
		out->codec.ctl.mixer = NULL;
		out->codec.ctl.elem = NULL;
		return -EINVAL;
	}

	snd_mixer_selem_get_playback_volume_range(out->codec.ctl.elem,
			&out->codec.ctl.lo, &out->codec.ctl.hi);

	/* Without the element's dB scale there is no honest way to turn a
	 * rung into a step, so the realtime path is refused rather than
	 * guessed at; the ordinary route still works. The range call is the
	 * test: a simple element with no dB in it fails it, there is no
	 * separate predicate to ask. */
	if (snd_mixer_selem_get_playback_dB_range(out->codec.ctl.elem,
			&out->codec.ctl.db_lo, &out->codec.ctl.db_hi) == 0 &&
	    out->codec.ctl.db_hi > out->codec.ctl.db_lo) {
		out->codec.ctl.has_db = true;
	} else {
		pw_log_warn("rt control: '%s' has no usable dB scale "
				"(linear or unknown); staying on the ordinary path", name);
	}

	snprintf(out->codec.card, sizeof(out->codec.card), "%s", card);
	snprintf(out->codec.elem, sizeof(out->codec.elem), "%s", elem);

	out->codec.ctl.ok = true;
	pw_log_info("rt control: '%s' on '%s', range %ld..%ld",
			elem, card, out->codec.ctl.lo, out->codec.ctl.hi);
	if (out->codec.ctl.has_db)
		pw_log_info("rt control: dB scale %ld..%ld (0.01 dB), so rung "
				"amplitudes map onto %ld..%ld",
				out->codec.ctl.db_lo, out->codec.ctl.db_hi,
				out->codec.ctl.lo, out->codec.ctl.hi);
	return 0;
}
/* Close the control. Only ever called with the realtime thread quiesced,
 * which is what keeps "one thread touches rt_ctl" true across a route
 * change rather than only across the lifetime of the module. */
void rt_ctl_close(struct output *out)
{
	if (out->codec.ctl.mixer != NULL) {
		snd_mixer_close(out->codec.ctl.mixer);
		out->codec.ctl.mixer = NULL;
	}
	out->codec.ctl.elem = NULL;
	out->codec.ctl.ok = false;
	out->codec.ctl.has_db = false;
	out->codec.card[0] = '\0';
	out->codec.elem[0] = '\0';
}
/* The realtime thread reads the control through these pointers, so a swap
 * has to be ordered against it: quiesce on that loop and wait for it, do
 * the blocking work here, publish on that loop. The blocking part stays
 * off the realtime loop on purpose, opening a mixer and loading its
 * elements is milliseconds and a millisecond there is an xrun. */
int rt_ctl_quiesce_cb(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	struct output *out = user_data;

	(void) loop; (void) async; (void) seq; (void) data; (void) size;
	out->codec.ctl.ok = false;
	out->codec.ctl.quiesced = true;
	return 0;
}
int rt_ctl_publish_cb(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	struct output *out = user_data;
	const uint32_t *usable = data;

	(void) loop; (void) async; (void) seq;
	if (size != sizeof(*usable))
		return -EINVAL;
	/* Published by the realtime loop, never written there by anyone else,
	 * so the thread that reads it is the one that flips it. The payload says
	 * whether the open worked: an entry that was held through the swap has to
	 * know at expiry whether there is a control to write or only the route
	 * left to fall back on. */
	out->codec.ctl.ok = *usable != 0;
	out->codec.ctl.quiesced = false;
	/* Whatever was held through the swap is due now, and the expiry does not
	 * re-arm while quiesced, so this is what releases it. If the open failed
	 * the expiry takes the route fallback instead: the entry is written
	 * either way, and nothing is swallowed by the swap. */
	if (out->codec.hwq_len > 0)
		hwq_arm(out);
	return 0;
}
/* Returns what the open did, because the caller may need to decide about
 * the element that was just handed over. `rt_ctl.ok` cannot answer that:
 * it is cleared here and published by the realtime loop, so on this thread
 * it reads false for a moment after even a successful open. */
/* Take the deadline away from the codec timer. Used when the queue changes
 * hands: an entry held through a control swap can still be armed on the codec
 * timerfd, and a timerfd left armed fires on the codec loop after the main loop
 * has taken the queue over -- two callbacks writing and retiring the same entry,
 * which is the state the ownership exists to prevent. A zero value disarms a
 * one-shot timer, and if it already fired there is nothing to disarm, so this is
 * harmless in that case. Clearing `pending` is the other half: a wake already in
 * hand when the handover took the codec lock reads the fd, finds nothing pending
 * and leaves the queue alone. */
static void rt_timer_disarm(struct output *out)
{
	struct itimerspec its = { { 0, 0 }, { 0, 0 } };

	if (!out->codec.timer_added)
		return;

	if (timerfd_settime(out->codec.timer.fd, TFD_TIMER_ABSTIME, &its, NULL) < 0)
		pw_log_warn("rt control: could not disarm the codec timer: %s",
				strerror(errno));
	out->codec.pending = false;
}

/* Hand the queue to the main loop. Used on the failure where the codec loop
 * stops taking invokes: the entry held through a control swap has already
 * consumed its timerfd and the callback that would re-arm it is the one that
 * just failed, so without this a release sits queued with nothing timing it.
 * The request arm moves with the ownership, or the codec thread would go on
 * appending to a queue the main loop drains.
 *
 * A caller with a codec loop must hold its lock here: this writes owner-only
 * queue fields, and the codec thread must not be inside codec_request() or
 * rt_timer_cb() while it does. */
static void owner_to_main_loop(struct output *out)
{
	struct impl *impl = out->impl;

	if (!vol_loadb_acq(&out->codec.owner_main)) {
		vol_storeb_rel(&out->codec.owner_main, true);
		maemo_vol_state_arm(&out->vstate,
				pw_context_get_main_loop(impl->ctx)->loop, codec_request, out);
	}

	/* Disarmed before the main timer is armed rather than after, so there is
	 * no instant in which both loops have a timer out for the same entry. */
	rt_timer_disarm(out);

	/* Armed whether or not the ownership moved here. A held entry has
	 * consumed its timerfd whoever owns the queue, and on an output that was
	 * already main-owned this is the only call that puts it back under a
	 * timer -- returning early when the flag was already set stranded the
	 * entry exactly as the failure it exists to fix did. hwq_arm() does
	 * nothing when the queue is empty. */
	hwq_arm(out);
}

int rt_ctl_rebind(struct output *out, const char *card, const char *elem)
{
	bool want = card != NULL && elem != NULL && card[0] != '\0' && elem[0] != '\0';
	int res = -ENOENT;
	uint32_t usable;

	/* Wait for the quiesce. There used to be no choice about not waiting:
	 * the codec thread blocked back here, so a blocking quiesce was one edge
	 * short of a deadlock. It does not any more -- every codec-thread request
	 * toward the main loop is deferred now -- and the wait is bounded by one
	 * iteration of that loop, a timerfd read and one control write, while
	 * this function already does milliseconds of blocking work right here.
	 * Waiting is what makes the close below safe: after this returns, no
	 * write is in flight through the handle being closed. */
	if (out->codec.loop != NULL) {
		if (spa_loop_invoke(out->codec.loop, rt_ctl_quiesce_cb, 0, NULL, 0,
				true, out) < 0) {
			/* Nothing was quiesced, so a write may well be in flight
			 * through the handle, and closing it is the use-after-free the
			 * quiesce exists to prevent. Refuse the rebind instead and leave
			 * the control as it is: the announcement that brought this will
			 * come again when the device settles, and a control that is
			 * still the old one is merely stale. */
			pw_log_error("rt control: could not quiesce '%s'; keeping the control it has",
					out->mixer_name);
			return -EIO;
		}
	} else {
		out->codec.ctl.ok = false;
		out->codec.ctl.quiesced = true;
	}

	rt_ctl_close(out);

	/* What the hardware holds stops being a known fact when the handle
	 * closes: the new route comes in at whatever its own store restored, so
	 * the remembered level is a fact about a different register. Unknown,
	 * the no-change guard below reads the control before it lets a raise be
	 * dropped as a restatement. */
	vol_storef(&out->codec.written, -1.0f);

	if (want) {
		res = rt_ctl_open(out, card, elem);
		if (res < 0)
			pw_log_warn("codec rebind: '%s' on '%s' refused", elem, card);
	} else {
		pw_log_info("codec rebind: this output has no hardware volume; "
				"absolute levels have no register to reach");
	}

	usable = out->codec.ctl.ok ? 1u : 0u;
	out->codec.ctl.ok = false;
	/* Published even when the open failed: the flag has to come down either
	 * way, or an entry held through the swap re-arms forever against a
	 * control that is never coming back. */
	if (out->codec.loop != NULL) {
		int tries = 3;
		int r = -EIO;

		/* Published even when the open failed: the flag has to come down
		 * either way, or an entry held through the swap re-arms forever
		 * against a control that is never coming back.
		 *
		 * Retried a few times first, because the usual reason an invoke
		 * fails is a full queue, and a full queue drains as the loop
		 * iterates. A retry that succeeds is a clean handover with one
		 * owner; a demotion is not, so it is the last resort. The pause is
		 * bounded and small: this call already blocks for the milliseconds
		 * it takes to open a mixer and load its elements. */
		while (tries-- > 0) {
			r = spa_loop_invoke(out->codec.loop, rt_ctl_publish_cb, 0, &usable,
					sizeof(usable), true, out);
			if (r >= 0)
				break;
			usleep(2000);
		}

		if (r < 0) {
			/* A loop that will not take an invoke is gone or at least not
			 * servicing it, and an entry held against a control that is
			 * never coming back is held forever: the held entry has already
			 * consumed its timerfd and the callback that re-arms it is the
			 * one that just failed. So the flags are set here and the queue
			 * goes to the main loop, which is the only thing left that can
			 * time it. */
			pw_log_error("rt control: could not publish '%s'; the control loop takes its deadlines",
					out->mixer_name);
			out->codec.ctl.ok = usable != 0;
			out->codec.ctl.quiesced = false;
			/* The handover is done under the codec loop's lock. The main loop
			 * is already blocked in this rebind and nothing on the codec
			 * thread blocks back toward it, so the lock cannot deadlock; what
			 * it buys is that the codec thread is not inside codec_request()
			 * or rt_timer_cb() while the main loop writes the owner-only
			 * queue fields. Without it the two loops really would touch the
			 * array at the same instant, and a stale read of the ownership
			 * flag could arm two timers for one entry.
			 *
			 * What is left after the unlock is narrower and unavoidable: a
			 * codec_request() already dequeued on the codec side can still
			 * append once. It appends to a queue the main loop now times, so
			 * the entry is written rather than lost, and the output retires
			 * with the node that owned it. */
			pw_loop_lock(out->codec.pwloop);
			owner_to_main_loop(out);
			pw_loop_unlock(out->codec.pwloop);
			/* The caller has to learn this rebind did not complete: the
			 * handle is open but published nowhere, and a caller told
			 * otherwise would not try again. */
			return -EIO;
		}
	} else {
		out->codec.ctl.ok = usable != 0;
		out->codec.ctl.quiesced = false;
	}
	return res;
}
int device_route_cb(void *data, int seq, uint32_t id, uint32_t index,
		uint32_t next, struct spa_pod *param)
{
	struct hw_vol_read *r = data;
	struct spa_pod_object *obj;
	const struct spa_pod_prop *found = NULL;
	struct spa_pod *item, *key;
	unsigned n = 0;

	(void) seq; (void) index; (void) next;

	if (id != SPA_PARAM_Route || param == NULL)
		return 0;

	obj = (struct spa_pod_object *) param;

	/* The route we were told about, and no other. */
	{
		const struct spa_pod_prop *pi = NULL;
		int32_t idx = -1;
		pi = spa_pod_object_find_prop(obj, pi, SPA_PARAM_ROUTE_index);
		if (pi == NULL || spa_pod_get_int(&pi->value, &idx) < 0 ||
		    (uint32_t) idx != r->want_index)
			return 0;
	}

	r->saw_route = true;

	found = spa_pod_object_find_prop(obj, found, SPA_PARAM_ROUTE_info);
	if (found == NULL || !spa_pod_is_struct(&found->value))
		return 0;

	/* The hint dict is a struct whose first member is the item count and
	 * whose rest are (String key, String value) pairs, so step over the
	 * count and then two at a time. */
	key = NULL;
	SPA_POD_STRUCT_FOREACH((struct spa_pod_struct *) &found->value, item) {
		if (n++ == 0)
			continue;
		if (key == NULL) {
			key = item;
			continue;
		}
		if (spa_pod_is_string(key) && spa_pod_is_string(item)) {
			const char *name = NULL;

			/* spa_pod_get_string reports success as 0, not as a
			 * length; checking > 0 here silently never matched
			 * and the element read as absent. */
			if (spa_pod_get_string(key, &name) == 0 &&
			    spa_streq(name, HW_VOLUME_ELEMENT_KEY)) {
				r->key_seen = true;
				if (spa_pod_get_string(item, &name) == 0)
					snprintf(r->elem, sizeof(r->elem), "%s", name);
				else
					r->elem[0] = '\0';
			}
		}
		key = NULL;
	}
	return 0;
}
/* Called on the control loop whenever the routing policy announces a
 * route, which is also the moment the element can have changed under us:
 * speaker to headphone is a route change on the same card, and the
 * control that carries the volume changes with it. */
void bind_announced_control(struct output *out)
{
	struct impl *impl = out->impl;
	struct hw_vol_read r = { .want_index = out->route.index };
	const struct pw_properties *dp;
	const char *cnum;
	char card[64];
	int res;

	if (!dev_usable(out))
		return;

	pw_impl_device_for_each_param(out->route.dev, 0, SPA_PARAM_Route, 0,
			UINT32_MAX, NULL, device_route_cb, &r);

	if (!r.saw_route) {
		if (impl->debug)
			pw_log_info("announced route %u not found on the device; "
					"keeping the configured codec control",
					out->route.index);
		return;
	}

	if (!r.key_seen || r.elem[0] == '\0') {
		if (out->codec.ctl.elem != NULL) {
			pw_log_info("announced output has no hardware volume "
					"control; codec path off");
			(void) rt_ctl_rebind(out, NULL, NULL);
		}
		return;
	}

	dp = pw_impl_device_get_properties(out->route.dev);
	cnum = dp != NULL ? pw_properties_get(dp, "alsa.card") : NULL;
	if (cnum == NULL) {
		pw_log_warn("announced element '%s' but device carries no card number",
				r.elem);
		return;
	}
	snprintf(card, sizeof(card), "hw:%s", cnum);

	read_abs_pair(out);

	/* The override is a substitution, not a second control: absolute
	 * playback moves this name and nothing else about the port changes.
	 * It is off when the port asked for nothing, when it asked for the
	 * name the route already declares -- then the two writers are the
	 * same writer and the deferral still has to happen -- and when the
	 * name cannot be opened. All three fail to today's behaviour.
	 *
	 * Warn every time rather than once per name: a match is not a
	 * configuration anyone should expect, route announcements are already
	 * deduplicated, and keeping a suppression table across a device that
	 * walks out of range costs more than the noise it saves. */
	const char *want = r.elem;
	bool sub = false;

	if (out->boost.elem[0] != '\0') {
		if (spa_streq(out->boost.elem, r.elem))
			pw_log_warn("codec control: '%s' is the announced control too; "
					"ignoring the configured absolute control",
					r.elem);
		else {
			want = out->boost.elem;
			sub = true;
		}
	}

	if (out->codec.ctl.elem != NULL && spa_streq(card, out->codec.card) &&
	    spa_streq(want, out->codec.elem)) {
		bind_abs_ceiling(out, sub);
		return;
	}

	pw_log_info("codec control: '%s' on '%s' (was '%s' on '%s')",
			want, card, out->codec.elem, out->codec.card);
	res = rt_ctl_rebind(out, card, want);

	if (sub && res < 0) {
		pw_log_warn("codec control: '%s' could not be opened; falling back to "
				"the announced '%s'", want, r.elem);
		rt_ctl_rebind(out, card, r.elem);
		sub = false;
	} else if (sub && (out->boost.step < out->codec.ctl.lo ||
			out->boost.step > out->codec.ctl.hi)) {
		pw_log_warn("codec control: step %ld is outside '%s' (%ld..%ld); "
				"falling back to the announced '%s'",
				out->boost.step, want, out->codec.ctl.lo, out->codec.ctl.hi,
				r.elem);
		rt_ctl_rebind(out, card, r.elem);
		sub = false;
	}

	bind_abs_ceiling(out, sub);
}
/* The ceiling an absolute stream is put at, as the amplitude the duck
 * divides by.
 *
 * On a substituted port that is the amplitude the configured step means,
 * not the top rung of a ladder that describes a different control. The
 * conversion happens here, once per announcement, so the write path can
 * carry the step itself and never meet a float. */
void bind_abs_ceiling(struct output *out, bool sub)
{
	bool changed = sub != vol_loadb(&out->boost.sub);
	float raise_amp = -1.0f;

	/* The gate follows the control, not the window alone: the window may
	 * have opened before this bind, and on an output that had no control
	 * then the gate stayed down. With a control now, it belongs up for the
	 * rest of the window; without one, it belongs down so the route stays
	 * the channel. */
	hw_gate(out, out->codec.ctl.ok && vol_loadb(&out->boost.active));

	vol_storeb(&out->boost.sub, sub);
	out->boost.duck = -1.0f;
	out->boost.restore_step = -1;

	if (sub) {
		raise_amp = rt_step_to_amp(out, out->boost.step);

		if (raise_amp > 0.0f)
			vol_storef(&out->boost.max, raise_amp);
		else
			pw_log_warn("absolute control: '%s' step %ld cannot be turned into "
					"an amplitude; using the announced ceiling",
					out->boost.elem, out->boost.step);

		/* What the stage holds now is what the release has to put back
		 * and what the duck has to compensate for. Read here rather
		 * than at the opening edge: this is the moment UCM's own
		 * sequence has finished, and the value only moves with the
		 * profile, which is what re-enters this function. */
		if (raise_amp > 0.0f) {
			long held;
			if (rt_ctl_read(out, &held)) {
				float held_amp = rt_step_to_amp(out, held);

				out->boost.restore_step = held;
				if (held_amp > 0.0f) {
					out->boost.duck = held_amp / raise_amp;
					if (out->boost.duck > 1.0f)
						out->boost.duck = 1.0f;
					pw_log_info("absolute control: '%s' step %ld -> %ld, "
							"duck %.4f for the window",
							out->boost.elem, held, out->boost.step,
							(double) out->boost.duck);
				}
			} else {
				pw_log_warn("absolute control: could not read '%s'; the "
						"window will raise without a duck or a "
						"restore", out->boost.elem);
			}
		}

		return;
	}

	if (changed)
		apply_tuning(out, tuning_for(out));
}
/* A rung amplitude to a control step, on the control loop.
 *
 * The amplitude is first pulled back onto its rung, so the ladder keeps
 * deciding which levels exist and where the ceiling is; only then is it
 * converted, through the element's own dB scale. Rounding is ours and
 * visible here, which is an improvement over the ALSA node doing it
 * silently -- the VM's ladder and codec disagree by about a decibel and
 * that disagreement used to be invisible. */
long rt_amp_to_step(struct output *out, float amp)
{
	long db, v;
	int rung;

	if (!out->codec.ctl.elem || !out->codec.ctl.has_db || out->map == NULL)
		return -1;

	rung = maemo_vol_map_step_for_amp(out->map, amp);

	if (amp <= 0.0f)
		return out->codec.ctl.lo;

	/* 0.01 dB, the unit the TLV uses. The amplitude is used as it
	 * arrived, because it already is a rung: the mixer only ever asks
	 * for levels the ladder has, and its ceiling is the ladder's top
	 * rung rather than the control's, so the ladder keeps deciding what
	 * exists and this only decides how to ask the hardware for it. */
	db = lround(2000.0 * log10((double) amp));

	/* The ladder's centibels are measured from PipeWire's unity, and
	 * PipeWire puts unity at the top of the control's TLV, not at its
	 * 0 dB -- which is how the tuning tables were generated: their own
	 * derivation is cB = (hardware_dB - tlv_max) * 100. So the rung's
	 * dB have to be shifted by the control's own maximum before they
	 * mean anything to the hardware. On a control that tops out at
	 * 0 dB this is invisible, which is how it stayed unnoticed; on the
	 * d4, whose HiFi volume runs to +12 dB, leaving it out puts every
	 * rung twelve decibels low and the ladder's top at -9 dB instead
	 * of the +3 dB the table says. */
	db += out->codec.ctl.db_hi;

	/* And the element itself answers the question, in its own steps:
	 * alsa-lib knows this element's scale, its steps need not be evenly
	 * spaced in dB and nothing here assumes they are. */
	if (snd_mixer_selem_ask_playback_dB_vol(out->codec.ctl.elem, db, 0, &v) < 0) {
		pw_log_warn("rt control: '%s' cannot produce %ld (0.01 dB)",
				out->codec.elem, db);
		return -1;
	}

	if (v < out->codec.ctl.lo)
		v = out->codec.ctl.lo;
	if (v > out->codec.ctl.hi)
		v = out->codec.ctl.hi;

	pw_log_debug("rt step: amp %.4f rung %d -> %ld (0.01 dB) -> step %ld",
			(double) amp, rung, db, v);
	return v;
}
/* The write itself, from the realtime thread: one call, one control
 * write underneath. Everything that had to be thought about was thought
 * about on the control loop before this was armed. */
void rt_ctl_write(struct output *out, long step)
{
	if (!out->codec.ctl.ok)
		return;

	if (snd_mixer_selem_set_playback_volume_all(out->codec.ctl.elem, step) < 0)
		pw_log_warn("rt control: write failed");
}
/* The inverse of rt_amp_to_step, and deliberately not a rung lookup: a
 * substituted control holds a level the ladder never produced, so the
 * answer has to come from the control's own dB scale. */
float rt_step_to_amp(struct output *out, long step)
{
	long db;

	if (!out->codec.ctl.elem || !out->codec.ctl.has_db)
		return -1.0f;

	if (snd_mixer_selem_ask_playback_vol_dB(out->codec.ctl.elem, step, &db) < 0)
		return -1.0f;

	/* The ladder's zero is PipeWire unity, which sits at the top of the
	 * control's dB range, not at its 0 dB -- the same shift
	 * rt_amp_to_step applies on the way out. */
	db -= out->codec.ctl.db_hi;

	return (float) pow(10.0, (double) db / 2000.0);
}
/* Read the control as it stands.
 *
 * The mixer caches values, and a bind can land while a window is open with
 * a write pending on the codec loop, so ask again rather than trusting
 * what the load left behind. */
bool rt_ctl_read(struct output *out, long *step)
{
	long v;

	if (!out->codec.ctl.elem)
		return false;

	if (snd_mixer_elem_value(out->codec.ctl.elem) < 0 ||
	    snd_mixer_selem_get_playback_volume(out->codec.ctl.elem,
			SND_MIXER_SCHN_MONO, &v) < 0) {
		pw_log_warn("rt control: read failed");
		return false;
	}

	*step = v;
	return true;
}
/* Runs on the control loop: hand the head of the queue to the data loop
 * so it can be armed there. Passed by value, so the data loop never
 * touches queue state it does not own. */
/* Our own realtime thread, with a loop of its own that holds exactly one
 * source: the codec timer.
 *
 * It used to sit on the mixer's data loop, which shares its poll with the
 * ALSA node. A timer queued there waits for whatever that loop is doing,
 * and when the USB ring is full that is a blocking write -- which is how
 * a timer that should answer in tens of microseconds was answering in six
 * milliseconds. Here there is nothing to wait behind, and the millisecond
 * a control write costs belongs to a thread no audio depends on. */
void *rt_thread_fn(void *data)
{
	struct output *out = data;

	/* The output, not the module. Each output has its own loop and its own
	 * thread, and a thread that resolved `the current output` at start up
	 * was two threads entering one loop, which the loop notices and says so
	 * with a pthread_equal assertion. */
	pw_loop_enter(out->codec.pwloop);
	while (vol_loadb(&out->codec.running))
		pw_loop_iterate(out->codec.pwloop, -1);
	pw_loop_leave(out->codec.pwloop);
	return NULL;
}
/* Bring up the realtime codec loop and its thread.
 *
 * One per output, brought up with that output's mixer: the control name
 * arrives with the route announcement, which is after init, and a thread
 * that has to be conjured up in the middle of a route change is a thread
 * that is missing until the first announcement. When the output has no
 * hardware volume the thread simply has nothing to do.
 * Idempotent, so a second call is free.
 */
void codec_thread_start(struct output *out)
{
	struct impl *impl = out->impl;
	if (out->codec.pwloop != NULL)
		return;

	struct spa_dict_item item = SPA_DICT_ITEM_INIT(SPA_KEY_THREAD_NAME,
							"maemo-codec");
	struct spa_dict props = SPA_DICT_INIT(&item, 1);

	out->codec.pwloop = pw_loop_new(NULL);
	if (out->codec.pwloop == NULL) {
		pw_log_warn("rt control: could not create the codec loop; "
				"staying on the control-loop timer");
		out->codec.ctl.ok = false;
	} else {
		out->codec.loop = out->codec.pwloop->loop;
		/* The deadline timer is created with the loop, before the thread
		 * starts, so "this output has a codec thread" and "this output has
		 * a codec timer" are one fact rather than two conditions that can
		 * disagree -- and two conditions that can disagree is exactly how a
		 * request ended up armed on one loop and its deadline timed on the
		 * other. Nothing else has touched this loop yet, so adding the
		 * source here is ordinary main-loop work. Without a timer this
		 * output simply keeps the control-loop owner it already has. */
		if (rt_timer_ensure(out) != 0) {
			pw_log_warn("rt control: no timer for the codec loop; "
					"staying on the control-loop timer");
			out->codec.loop = NULL;
			pw_loop_destroy(out->codec.pwloop);
			out->codec.pwloop = NULL;
			out->codec.ctl.ok = false;
			return;
		}
		vol_storeb(&out->codec.running, true);
		/* The thread utils matter. pw_thread_utils_create() uses
		 * the default implementation, which is the plain pthread
		 * one and has no RTKit to talk to; module-rt publishes its
		 * own into the context, and that is the one that asks
		 * RTKit for a priority and an RT budget. Asking the
		 * default for realtime just fails. */
		out->codec.tu = pw_context_get_object(impl->ctx,
					SPA_TYPE_INTERFACE_ThreadUtils);
		if (out->codec.tu == NULL)
			out->codec.tu = pw_thread_utils_get();
		out->codec.thr = spa_thread_utils_create(out->codec.tu, &props,
					rt_thread_fn, out);
		if (out->codec.thr != NULL) {
			/* From here the request path is realtime end to
			 * end: the mixer's cycle arms the codec loop
			 * directly, so a release no longer queues behind
			 * the graph teardown a notification leaves behind
			 * it on the control loop. */
			maemo_vol_state_arm(&out->vstate, out->codec.loop,
					codec_request, out);
			vol_storeb_rel(&out->codec.owner_main, false);
			pw_log_info("rt control: codec loop owns the queue");
		}
		if (out->codec.thr == NULL) {
			pw_log_warn("rt control: could not start the codec "
					"thread; staying on the control-loop timer");
			vol_storeb(&out->codec.running, false);
			/* The timer went in with the loop and the loop is going
			 * away, so it goes too: nothing will reach it again and
			 * the teardown in output_stop() keys off the loop. */
			if (out->codec.timer_added) {
				close(out->codec.timer.fd);
				out->codec.timer_added = false;
			}
			out->codec.loop = NULL;
			pw_loop_destroy(out->codec.pwloop);
			out->codec.pwloop = NULL;
			out->codec.ctl.ok = false;
		} else {
			/* -1 means whatever RTKit is configured to hand
			 * out, which is what the audio loops get. */
			int r = spa_thread_utils_acquire_rt(out->codec.tu,
					out->codec.thr, -1);
			/* RTKit answers asynchronously: -EINPROGRESS means the
			 * request was taken and the priority lands a moment later,
			 * which is what the thread reports as RR in the end. Calling
			 * that a refusal sends whoever reads the log after an xrun
			 * looking for a problem that is not there. */
			if (r == 0)
				pw_log_info("rt control: codec thread up, realtime granted");
			else if (r == -EINPROGRESS)
				pw_log_info("rt control: codec thread up, realtime requested from RTKit");
			else
				pw_log_warn("rt control: codec thread up, realtime refused: %s",
						spa_strerror(r));
		}
	}
}
/* Nothing to do; used to wake the loop out of its poll when stopping. */
int rt_wake_cb(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	(void) loop; (void) async; (void) seq; (void) data; (void) size;
	(void) user_data;
	return 0;
}
uint64_t rt_next_wake(uint64_t deadline, uint64_t now)
{
	uint64_t left;

	if (now >= deadline)
		return now;
	left = deadline - now;
	if (left > RT_COARSE_WINDOW) {
		/* Sleep the excess, but never in one long piece: a coarse
		 * wake that arrives later than the window leaves the fine
		 * steps nothing to recover with, and the deep idle tail on
		 * this hardware is wider than the window. Capping the piece
		 * bounds how far out of touch we can ever be. */
		uint64_t w = left - RT_COARSE_WINDOW;
		return now + (w > RT_COARSE_MAX ? RT_COARSE_MAX : w);
	}
	if (left > RT_FINE_STEP)
		return now + RT_FINE_STEP;
	return deadline;
}
void rt_arm_at(struct output *out, uint64_t when)
{
	struct itimerspec its = {
		.it_value = {
			.tv_sec = (time_t) (when / 1000000000u),
			.tv_nsec = (long) (when % 1000000000u),
		},
	};

	if (timerfd_settime(out->codec.timer.fd, TFD_TIMER_ABSTIME, &its, NULL) < 0)
		pw_log_warn("rt control: could not arm: %s", strerror(errno));
}
/* The codec loop's own timer, created once. The SPA timer interface
 * belongs to the loop utils, which a plain loop does not carry, so a
 * timerfd added to the codec loop is how a timed callback gets onto
 * the realtime thread. */
int rt_timer_ensure(struct output *out)
{
	int fd;

	if (out->codec.timer_added)
		return 0;

	fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (fd < 0) {
		pw_log_warn("rt control: no timerfd: %s", strerror(errno));
		return -errno;
	}
	out->codec.timer.fd = fd;
	out->codec.timer.mask = SPA_IO_IN;
	out->codec.timer.func = rt_timer_cb;
	/* The output, not the module: with two cards there are two codec
	 * threads and two queues, and a callback that resolves "the current
	 * one" writes whichever card became current in between. */
	out->codec.timer.data = out;
	if (spa_loop_add_source(out->codec.loop, &out->codec.timer) < 0) {
		pw_log_warn("rt control: could not add the timer to the codec loop");
		close(out->codec.timer.fd);
		out->codec.timer_added = false;
		return -EIO;
	}
	out->codec.timer_added = true;
	return 0;
}
/* Runs on the realtime thread. Two things only: write what is due, and hand
 * back to the control loop what it needs to know. The queue belongs to this
 * thread whenever this thread exists, so nothing here asks the control loop
 * for permission and nothing on the control loop reaches in here. */
void rt_timer_cb(struct spa_source *source)
{
	struct output *out = source->data;
	struct impl *impl = out->impl;
	struct timespec ts;
	struct rt_done done;
	uint64_t now, expirations = 0;

	if (read(out->codec.timer.fd, &expirations, sizeof(expirations)) < 0) {
		pw_log_warn("rt timer fired but read failed: %s", strerror(errno));
		return;
	}
	if (!out->codec.pending)
		return;

	/* The queue can change hands while this timer is armed. The handover
	 * disarms the fd and clears `pending`, but a wake already in hand when the
	 * handover took the codec lock gets here anyway. Nothing is written and
	 * nothing is retired from a queue this loop no longer owns: the main loop
	 * has its own timer out for the entry now. */
	if (vol_loadb_acq(&out->codec.owner_main)) {
		pw_log_debug("rt step: '%s' queue belongs to the control loop now",
				out->mixer_name);
		return;
	}

	clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (uint64_t) ts.tv_sec * 1000000000u + ts.tv_nsec;

	/* Not due. Nothing distinguishes this wake from any other except
	 * that the clock has not arrived yet, so the answer is to ask
	 * again for whatever the deadline still wants, and nothing is
	 * written and nothing is retired until it has. */
	if (now < out->codec.deadline) {
		pw_log_debug("rt step: '%s' early wake %.3f ms before the deadline",
			out->mixer_name,
			(double) (out->codec.deadline - now) / 1e6);
		rt_arm_at(out, rt_next_wake(out->codec.deadline, now));
		return;
	}

	/* A control being swapped out is the one reason to consume nothing: the
	 * entry stays armed and the publish callback, which runs on this loop,
	 * re-arms it once there is a handle again. Nothing is re-armed here
	 * because the deadline may already be behind us, and arming for a past
	 * instant fires immediately -- on a realtime thread that is a spin for
	 * as long as the rebind takes, and opening a mixer is milliseconds. This
	 * is also not the same state as having no control at all, which has to
	 * be written through the route rather than held forever. */
	if (out->codec.ctl.quiesced) {
		pw_log_debug("rt step: '%s' control quiesced, deadline held",
			out->mixer_name);
		return;
	}

	out->codec.pending = false;
	{
		/* What chooses the channel is whether a control is usable now, not
		 * whether a step exists. A substituted entry arrives with a step of
		 * its own, so after a rebind that ended with no control the old test
		 * saw a step, handed it to a closed handle, watched rt_ctl_write()
		 * decline it, and retired the entry with nothing written at all. And
		 * the step is settled here rather than at arm time for the same
		 * reason: a rebind between the arming and this instant swapped the
		 * dB scale under a stored step, and a number snapped onto the wrong
		 * ladder is a corruption, not a rounding. */
		bool usable = out->codec.ctl.elem != NULL && out->codec.ctl.ok;
		long step = -1;

		if (usable)
			step = out->codec.step >= 0 ? out->codec.step :
				rt_amp_to_step(out, out->codec.value);

		if (step >= 0) {
			out->codec.step = step;
			rt_ctl_write(out, step);
		} else if (!usable || !vol_loadb(&out->boost.sub)) {
			/* Either there is no control at all, in which case the
			 * substitution has nothing left to substitute and the route
			 * is the only channel there is, or there is one with no
			 * usable scale on a port that was never substituted. What is
			 * deliberately not written is a substituted port whose own
			 * control is open but unscaled: a route write lands on the
			 * control the substitution exists to keep still. */
			struct route_mirror m = { out->id, out->codec.value };
			pw_log_debug("rt step: '%s' no usable control, handing %.4f to the route",
					out->mixer_name, (double) out->codec.value);
			spa_loop_invoke(pw_context_get_main_loop(impl->ctx)->loop,
					route_write_cb, 0, &m, sizeof(m), false, impl);
		} else {
			pw_log_warn("rt step: '%s' has no channel for %.4f; level not written",
					out->mixer_name, (double) out->codec.value);
		}
	}

	/* The guard band, checked where it can actually be violated.
	 *
	 * "Raise late, lower early" is not a jitter allowance: it is the
	 * interval that guarantees the bed is already ducked before the
	 * codec goes up, and already back down before the duck is lifted.
	 * Violate it and the music is audible at codec maximum, which is
	 * the one failure a listener hears as a bump. So: a release that
	 * lands later than its margin, or a raise that lands earlier than
	 * its margin, has exposed the music for the difference. */
	{
		bool raise = vol_loadb(&out->codec.raise);
		int64_t margin = raise ? vol_loadi64(&out->sink.raise_margin_ns)
				       : vol_loadi64(&out->sink.lower_margin_ns);
		int64_t exposed = raise
			? ((int64_t) out->codec.deadline - (int64_t) now) - margin
			: ((int64_t) now - (int64_t) out->codec.deadline) - margin;
		if (exposed > 0)
			pw_log_warn("EXPOSED: '%s' music at codec max for %.3f ms (%s; "
					"late %.3f ms, guard %+.3f ms)",
					out->mixer_name,
					(double) exposed / 1e6,
					raise ? "raise landed early"
					    : "release landed late",
					(double) (now > out->codec.deadline ?
						  now - out->codec.deadline : 0) / 1e6,
					(double) margin / 1e6);
	}

	/* Retire exactly as before: the write covered the armed entry and
	 * anything that came due alongside it, and the queue keeps its deadline
	 * order throughout. Recording what was written does not wait for a
	 * control loop that may be busy with graph work. */
	while (out->codec.hwq_len > 0 && out->codec.hwq[0].deadline <= now) {
		vol_storef(&out->codec.written, out->codec.hwq[0].value);
		memmove(&out->codec.hwq[0], &out->codec.hwq[1],
				(out->codec.hwq_len - 1) * sizeof(out->codec.hwq[0]));
		out->codec.hwq_len--;
	}

	done.now_ns = now;
	done.step = out->codec.step;
	done.amp = out->codec.value;
	done.out_id = out->id;
	done.queue_empty = out->codec.hwq_len == 0 ? 1u : 0u;
	spa_loop_invoke(pw_context_get_main_loop(impl->ctx)->loop,
			rt_done_cb, 0, &done, sizeof(done), false, impl);

	hwq_arm(out);
}
/* Runs on the control loop after a realtime write. It is a report, not a
 * hand-over: the codec loop owns the queue and has already retired what the
 * write covered, so the only thing to do here is what the main loop can only
 * learn from the other side -- that the queue is empty, which is the moment
 * the graph stops owing the mixer a cycle for a codec deadline. */
int rt_done_cb(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	struct impl *impl = user_data;
	const struct rt_done *done = data;
	struct output *out;

	(void) loop; (void) async; (void) seq;
	if (size != sizeof(*done))
		return -EINVAL;

	/* Deferred, so the output it was armed for may have been retired in
	 * the meantime; the id is what says so. */
	out = output_lookup(impl, done->out_id);
	if (out == NULL)
		return 0;

	if (done->queue_empty)
		hold_update(out);
	return 0;
}
void hwq_arm(struct output *out)
{
	struct impl *impl = out->impl;
	struct timespec ts;
	uint64_t due;

	if (out->codec.hwq_len == 0)
		return;

	/* The codec loop owns this queue whenever it is the owner, control or no
	 * control: what it does at expiry differs, not who times it. Only the
	 * degraded case -- no codec thread, no timer, or a codec loop that
	 * stopped taking invokes -- leaves the deadline to a main-loop timer,
	 * and there the main loop owns the queue outright. The timer came into
	 * existence with the loop, so there is no path in which this loop holds
	 * the request arm and the main loop times the deadline; if the timer is
	 * somehow not there the entry stays queued, because a queue timed by two
	 * loops is worse than a deadline missed. */
	if (!vol_loadb_acq(&out->codec.owner_main)) {
		if (rt_timer_ensure(out) != 0) {
			pw_log_error("rt control: '%s' has no timer; deadline not armed",
					out->mixer_name);
			return;
		}
		out->codec.deadline = out->codec.hwq[0].deadline;
		out->codec.value = out->codec.hwq[0].value;
		out->codec.raise = out->codec.hwq[0].raise;
		/* The raw step, -1 when the entry wants the ladder: the number
		 * the hardware gets is settled at expiry, from the control open
		 * then, not from one that was open when this was armed. */
		out->codec.step = out->codec.hwq[0].step;
		out->codec.pending = true;
		{
			uint64_t now = now_ns();
			rt_arm_at(out, rt_next_wake(out->codec.deadline, now));
			pw_log_debug("rt arm: '%s' amp %.4f step %ld, deadline +%.3f ms",
					out->mixer_name,
					(double) out->codec.value,
					out->codec.step,
					(double) (out->codec.deadline > now ?
						(int64_t) (out->codec.deadline - now) / 1e6 : 0.0));
		}
		return;
	}

	due = out->codec.hwq[0].deadline;
	ts.tv_sec = (time_t) (due / 1000000000u);
	ts.tv_nsec = (long) (due % 1000000000u);
	if (pw_loop_update_timer(pw_context_get_main_loop(impl->ctx),
			out->codec.hw_timer, &ts, NULL, true) < 0)
		pw_log_error("could not arm the codec write at %" PRIu64, due);
}
/* Runs on the control loop, handed over from the data loop by the mixer.
 *
 * The mixer supplies the instant and the direction only. The value is
 * resolved when the timer fires, not here: a slider move during absolute
 * playback changes the rung that the release must land on, and freezing the
 * number at decision time would restore a level the user has since moved
 * away from. */
/* The bump/dip harness still speaks the older payload shape; adapt it to
 * the same queue so the test exercises the real path. */
int swstep_request_cb(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	const struct maemo_hw_change *ch = data;
	struct impl *impl = user_data;

	(void) loop; (void) async; (void) seq;
	if (size != sizeof(*ch))
		return -EINVAL;
	/* The harness has no per-output identity, so it drives whatever is
	 * current; the real path arms per output and never comes through
	 * here. */
	if (impl->out == NULL)
		return 0;
	return codec_request(impl->out, ch->deadline_ns, ch->value >= 1.0f);
}
int codec_request(void *user_data, uint64_t deadline_ns, bool raise)
{
	struct output *out = user_data;
	struct impl *impl = out->impl;

	/* With a substituted control the release cannot use the remembered
	 * rung: that number belongs to the announced control, which this
	 * window never touched. What has to go back is what the substituted
	 * control held before the raise, so read it here, at the opening
	 * edge only -- an overlapping window finds the control already at
	 * the raise level, and remembering that would strand it there. */
	if (raise && vol_loadb(&out->boost.sub) && out->boost.restore_step < 0) {
		long step;
		if (rt_ctl_read(out, &step))
			out->boost.restore_step = step;
	}

	/* On a substituted port both edges are raw steps, the one from
	 * configuration and the one read back, and the queue wants a scalar
	 * to order requests by. A step is monotone with loudness, so the step
	 * is used as that scalar and written as it stands: no conversion in
	 * either direction, and nothing from the ladder, which describes
	 * another control entirely. */
	long sub_step = -1;
	if (vol_loadb(&out->boost.sub)) {
		sub_step = raise ? out->boost.step : out->boost.restore_step;
		if (sub_step < 0) {
			/* Nothing was read at the opening edge, so no level
			 * belongs to this control: leaving it where it is beats
			 * inventing one. */
			pw_log_info("codec release skipped: '%s' could not be read "
					"when the window opened", out->boost.elem);
			return 0;
		}
	}

	float desired;	int64_t margin;
	float written;
	size_t i, len;
	bool found = false;

	/* Runs on the codec loop when the direct control is live, which is
	 * the only thing that makes it a realtime path: the request reached
	 * this thread through the loop's own invoke ring, so there is no
	 * lock here and nothing that can be held by the control loop. The
	 * level bookkeeping below is read as atomics for the same reason. */

	if (out->codec.hwq_len >= HWQ) {
		/* Nokia prunes superseded entries rather than letting the
		 * queue fill. Dropping the oldest pending request is the
		 * conservative failure: the newest one reflects what the
		 * user is doing now. */
		pw_log_warn("codec queue full (%u); dropping the oldest", out->codec.hwq_len);
		memmove(&out->codec.hwq[0], &out->codec.hwq[1],
				(out->codec.hwq_len - 1) * sizeof(out->codec.hwq[0]));
		out->codec.hwq_len--;
	}

	/* The value is resolved now rather than at arm time, and the release
	 * prefers what the control actually held when the window opened.
	 * Read at the opening edge only: with overlapping absolute streams
	 * the control is already at MAX when the second one starts, and a
	 * readback taken there would make MAX the release target and leave
	 * the codec stuck at full volume with nothing pending. */
	desired = sub_step >= 0 ? (float) sub_step :
			(raise ? vol_loadf(&out->boost.max) :
				(vol_loadb(&out->boost.slider_during) ||
					vol_loadf(&out->boost.restore) < 0.0f ?
					vol_loadf(&out->codec.amp) : vol_loadf(&out->boost.restore)));

	/* The deadline is the one the mixer asked for, `now + clock.delay` of
	 * the cycle whose samples the change applies to. Nothing is added for
	 * a sink's declared distance, an ALSA sink declares none and its delay
	 * is already on the graph clock. */

	/* Signed so a value can be expressed in either direction, but the
	 * convention is the reference's: "raise late, lower early". A later
	 * release is therefore a negative lower margin, which reads backwards
	 * against the intention -- noted rather than changed, because the
	 * margin also serves the spacing rule below and the two are entangled
	 * more deeply than looks obvious. */
	margin = raise ? vol_loadi64(&out->sink.raise_margin_ns)
		       : vol_loadi64(&out->sink.lower_margin_ns);

	if (!vol_loadb(&out->sink.sync)) {
		/* A sink whose hardware cannot be timed still has both edges to
		 * meet, it just has no graph clock to aim them at.
		 *
		 * The software duck does not take effect where it is applied. It
		 * lands on samples that are then written to the device, and those
		 * are heard one buffer-depth later, so the hardware half has to
		 * arrive with them rather than ahead of them. Where the sink
		 * declares no distance at all -- a Bluetooth output declares none
		 * on the clock because its level is an AVRCP command whose latency
		 * is a D-Bus call, an over-the-air round trip and whatever the
		 * headset decides -- the honest instant is now. But the sink does
		 * declare a distance in its Latency param, and that one is the
		 * route to the headset's DAC, so it is what the edge is aimed at:
		 * the raise then lands with the first sample that needs it instead
		 * of a hundred milliseconds early, boosting the music still in
		 * flight, and the release waits for the last one instead of
		 * arriving while it is still audible.
		 *
		 * Read at the instant the edge is armed and not remembered, since
		 * the number belongs to the transport and a codec switch moves it.
		 * What is left for the margins is only the command path, which
		 * nothing publishes and every device answers differently.
		 *
		 * Absolute, because that is what the queue holds, the mixer hands
		 * an instant and not an interval. A relative value here reads as a
		 * deadline in 1970 and the entry sits for seventeen seconds. */
		struct timespec ts;
		int64_t lat = __atomic_load_n(&out->sink.declared_lat_ns,
				__ATOMIC_RELAXED);

		clock_gettime(CLOCK_MONOTONIC, &ts);
		deadline_ns = (uint64_t) ts.tv_sec * 1000000000u + ts.tv_nsec;

		if (lat > 0) {
			deadline_ns += (uint64_t) lat;
			if (impl->debug)
				pw_log_info("no hardware stage on '%s'; the %s is aimed at "
						"the declared %.1f ms",
						out->sink.name, raise ? "raise" : "release",
						(double) lat / 1e6);
		}
	}

	/* Nokia's push, transcribed. Three things happen here that my earlier
	 * version got wrong, and each of them matters:
	 *
	 * 1. A request that would restate the level the hardware already
	 *    holds, with nothing in flight, is dropped outright. Without it
	 *    every click writes the codec twice for no change.
	 * 2. The margin is not a fixed offset on the direction. It is applied
	 *    only when the shifted instant still lands beyond the entry being
	 *    compared against, walking back from the newest. That is what
	 *    keeps a burst of close-together requests from each pushing the
	 *    next one further out without bound.
	 * 3. The new entry is inserted in time order and everything *behind*
	 *    it is dropped -- "we can ignore volume events that came earlier
	 *    but should happen later than this".
	 *
	 * The one thing deliberately not copied is the rewind: Nokia rewrites
	 * the sample timeline when it shifts a change, and our timing comes
	 * from the graph clock instead, so there is nothing to rewind. */

	/* 1: no change, nothing in flight. The record is not allowed to suppress
	 * a write on its own: a route switch tears the mixer's cycle down at the
	 * moment an edge is due, the profile puts its own level back, and the
	 * record still names the old control's ceiling. So the control is read
	 * and the write is dropped only when the hardware agrees. Where it
	 * cannot be read -- no control, or a read failure -- the record stands. */
	written = vol_loadf(&out->codec.written);
	if (out->codec.hwq_len == 0 && written >= 0.0f &&
	    fabsf(desired - written) < 1e-6f) {
		long held = -1;
		float holds = written;

		if (rt_ctl_read(out, &held))
			holds = sub_step >= 0 ? (float) held : rt_step_to_amp(out, held);

		if (holds >= 0.0f && fabsf(desired - holds) < 1e-6f) {
			pw_log_debug("rt step: '%s' %.4f already held; nothing in flight",
					out->mixer_name, (double) desired);
			hold_update_async(out, true);
			return 0;
		}

		pw_log_info("rt step: '%s' believed %.4f, the control holds %.4f; writing anyway",
				out->mixer_name, (double) written, (double) holds);
		vol_storef(&out->codec.written, holds);
	}

	/* 2: walk back from the newest entry to the first one this change may
	 *    have to be shifted past. Unsigned arithmetic is avoided on the
	 *    lower side: a margin that would push the instant before zero is
	 *    not a margin, it is a bug waiting to wrap. */
	uint64_t asked_ns = deadline_ns;
	int behind = -1;
	size_t qlen_before = out->codec.hwq_len;

	for (i = out->codec.hwq_len; i > 0; i--) {
		unsigned int k = i - 1;
		float seen = out->codec.hwq[k].value;

		found = false;
		if (desired > seen) {
			if ((int64_t) deadline_ns + margin > (int64_t) out->codec.hwq[k].deadline) {
				deadline_ns = (uint64_t) ((int64_t) deadline_ns + margin);
				behind = (int) k;
				found = true;
				break;
			}
		} else if ((int64_t) deadline_ns > (int64_t) out->codec.hwq[k].deadline + margin) {
			deadline_ns = (uint64_t) ((int64_t) deadline_ns - margin);
			behind = (int) k;
			found = true;
			break;
		}
	}

	/* found == false means the walk ran off the front: nothing to sit
	 * behind. Note this is not the same as i == 0, which is what an
	 * earlier version tested -- with an empty queue the counter had
	 * already wrapped, and the entry landed outside the array. */
	if (!found) {
		/* Nothing to sit behind: aim against the level the hardware
		 * actually holds, not against a queued entry. */
		if (desired > written)
			deadline_ns = (uint64_t) ((int64_t) deadline_ns + margin);
		else
			deadline_ns = ((int64_t) deadline_ns - margin > 0)
				? (uint64_t) ((int64_t) deadline_ns - margin) : 0;
		len = 1;
	} else {
		/* The entry found above -- index i - 1 -- is the one this
		 * request must sit *behind*, so it survives: the reference
		 * inserts after it and frees only what follows the new entry,
		 * which is everything scheduled later than the new one.
		 *
		 * Writing at index i - 1 instead, which an earlier version did
		 * while the comment already said otherwise, overwrites the
		 * entry being preserved. The visible failure was a release
		 * deleted by the next attack: the duck had already been lifted
		 * on the promise of that release, so the codec sat at maximum
		 * under un-ducked music. It showed as a bump on every click in
		 * a burst, and as a queue that never exceeded one entry. */
		len = i + 1;
	}
	out->codec.hwq[len - 1].deadline = deadline_ns;
	out->codec.hwq[len - 1].value = desired;
	out->codec.hwq[len - 1].raise = raise;
	out->codec.hwq[len - 1].step = sub_step;
	out->codec.hwq_len = len;

	{
		struct timespec ts;
		uint64_t now;
		char want[32];

		/* A substituted request carries a raw step, and printing it
		 * where an amplitude goes reads like a level of eleven. */
		if (sub_step >= 0)
			snprintf(want, sizeof(want), "step %ld", sub_step);
		else
			snprintf(want, sizeof(want), "%.4f", (double) desired);

		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = (uint64_t) ts.tv_sec * 1000000000u + ts.tv_nsec;
		pw_log_debug("codec %s -> %s armed for +%.3f ms (queue %u)"
				" | margin %+.3f ms"
				" | sync %d | hw %.4f"
				" | asked +%.3f ms | shift %+.3f ms | behind %d | qlen %u"
				" | '%s'",
				raise ? "raise" : "release", want,
				deadline_ns > now ? (double) (deadline_ns - now) / 1e6
						  : 0.0, out->codec.hwq_len,
				(double) margin / 1e6,
				vol_loadb(&out->sink.sync), (double) vol_loadf(&out->codec.amp),
				asked_ns > now ? (double) (asked_ns - now) / 1e6 : 0.0,
				(double) ((int64_t) deadline_ns - (int64_t) asked_ns) / 1e6,
				behind, (unsigned int) qlen_before, out->mixer_name);
	}

	/* The release is in the queue now, so the graph is no longer needed to
	 * meet it, the codec timer writes it on its own loop. Until this point
	 * the hold was what kept a cycle coming. The flag itself is the main
	 * loop's to clear -- it is the thread that sets it. */
	if (!raise && vol_loadb(&out->sink.owe_release))
		hold_update_async(out, true);

	hwq_arm(out);
	return 0;
}
/* The drain runs on the codec thread and the level it writes is a node
 * property, which is main-loop work, so both halves of the write are handed
 * over rather than done here. Doing them here asserted on the device, inside
 * the protocol marshalling of the info change. */
static int route_write_cb(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	struct impl *impl = user_data;
	const struct route_mirror *m = data;
	struct output *out;

	(void) loop; (void) async; (void) seq;
	if (size != sizeof(*m))
		return 0;

	out = output_lookup(impl, m->out_id);
	if (out == NULL)
		return 0;

	write_route_volume(out, m->amp, false);
	return 0;
}

void hw_timer_cb(void *data, uint64_t expirations)
{
	struct output *out = data;

	uint64_t now, last_due = 0;
	struct timespec ts;
	float value = -1.0f;
	unsigned int done = 0;

	/* The degraded path: there is no codec thread for this output, so the
	 * main loop owns its queue outright -- drains it, writes the route and
	 * re-arms its own timer. Nothing here reaches into a queue another
	 * thread might be touching, because there is no other thread. */
	(void) expirations;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (uint64_t) ts.tv_sec * 1000000000u + ts.tv_nsec;

	if (out->codec.hwq_len > SPA_N_ELEMENTS(out->codec.hwq)) {
		pw_log_error("hardware queue length out of range: %u", out->codec.hwq_len);
		out->codec.hwq_len = 0;
	}

	/* Everything that is due is collapsed into the newest of them: two
	 * requests in the same direction are the same request, and a later
	 * one in the other direction supersedes the earlier. That is
	 * Nokia's pruning -- "we can ignore volume events that came earlier
	 * but should happen later than this" -- and it is what took his
	 * write count from 8 to 4 on a burst of four clicks. */
	while (out->codec.hwq_len > 0 && out->codec.hwq[0].deadline <= now) {
		value = out->codec.hwq[0].value;
		last_due = out->codec.hwq[0].deadline;
		/* Every due entry is drained before a single write is issued:
		 * the codec jumps to the newest level, it does not visit the
		 * intermediates on the way.
		 *
		 * Shift, do not swap: the array is kept in deadline order and
		 * "the newest due entry wins" depends on walking it in that
		 * order. Swapping the tail to the front would leave the queue
		 * unordered, and the entry armed next would be whichever
		 * happened to be last rather than the one due soonest. */
		memmove(&out->codec.hwq[0], &out->codec.hwq[1],
				(out->codec.hwq_len - 1) * sizeof(out->codec.hwq[0]));
		out->codec.hwq_len--;
		done++;
	}

	if (done == 0) {
		hwq_arm(out);
		return;
	}

	if (now > last_due) {
		pw_log_warn("codec write %.3f ms late (%u collapsed)",
				(now - last_due) / 1e6, done);
	}

	pw_log_info("codec -> %.4f (%u due, %u still queued)",
			(double) value, done, out->codec.hwq_len);
	vol_storef(&out->codec.written, value);

	/* Nothing in this queue is a user level: it is fed only by the
	 * mixer's absolute-volume arming, so the drain never persists.
	 *
	 * On a substituted port the mirror is worse than pointless: a route
	 * param always lands on the control the route declares, which is the
	 * one the substitution exists to keep still. */
	if (!vol_loadb(&out->boost.sub)) {
		struct route_mirror m = { out->id, value };
		spa_loop_invoke(pw_context_get_main_loop(out->impl->ctx)->loop,
				route_write_cb, 0, &m, sizeof(m), false, out->impl);
	}

	/* Nothing owed: the mixer may stop asking for the extra cycles it
	 * only needed to arm this write. This is the main loop, so the hold is
	 * recomputed here rather than asked for. */
	if (out->codec.hwq_len == 0)
		hold_update(out);
	hwq_arm(out);
}
int write_route_volume(struct output *out, float amp, bool save)
{
	struct impl *impl = out->impl;
	uint8_t buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_pod_frame f[2];
	struct spa_pod *param;
	float vols[8];
	uint32_t n = out->route.channels;

	if (!dev_usable(out)) {
		pw_log_debug("no device resolved yet; level %.4f not written",
				(double) amp);
		return -ENODEV;
	}

	if (n == 0 || n > 8)
		n = 2;

	/* The release that undoes a notification writes back the level the
	 * target already wrote, and every write is a route param change that
	 * pipewire-pulse announces as a sink volume change, so one key press
	 * woke the applet half a dozen times to learn what it already knew.
	 * A transient repeat of the level already there is dropped; a write
	 * that asks to persist is never dropped, so nothing can be lost. */
	if (!save && amp == out->route.written) {
		pw_log_debug("route volume already %.4f; not written", (double) amp);
		return 0;
	}

	for (uint32_t i = 0; i < n; i++)
		vols[i] = amp;

	spa_pod_builder_push_object(&b, &f[0],
			SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
	spa_pod_builder_add(&b,
			SPA_PARAM_ROUTE_index,  SPA_POD_Int(out->route.index),
			SPA_PARAM_ROUTE_device, SPA_POD_Int(out->route.dev_idx),
			0);
	spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
	spa_pod_builder_push_object(&b, &f[1],
			SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_add(&b,
			SPA_PROP_channelVolumes,
			SPA_POD_Array(sizeof(float), SPA_TYPE_Float, n, vols), 0);
	spa_pod_builder_prop(&b, SPA_PROP_mute, 0);
	spa_pod_builder_bool(&b, false);	/* never muted from here */
	spa_pod_builder_pop(&b, &f[1]);

	/* Two independent questions, and conflating them is what let MAX
	 * into the per-device store: `save_requested` is whether this device
	 * participates in persistence at all, `save` is whether THIS value
	 * should be remembered. The absolute pair answers no to the second
	 * -- MAX is not a user level, and the release that follows it is
	 * only the undo of a transient, so neither belongs in the store.
	 * WirePlumber restores route volumes when a route becomes active
	 * again, so a device switched away from mid-notification comes back
	 * at the level the user set, provided MAX never got stored. */
	if (save && impl->save_requested) {
		spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_save, 0);
		spa_pod_builder_bool(&b, true);
	}
	param = spa_pod_builder_pop(&b, &f[0]);

	/* `save` asks the store not to remember this level. It used to also
	 * pass a transient flag so the device would not announce the write,
	 * but this path is now the fallback -- when the module owns a control
	 * handle the write happens on the codec loop and never comes here --
	 * so there is nothing left to keep quiet and no reason to ask. */
	uint32_t flags = 0;
	int rc = pw_impl_device_set_param(out->route.dev, SPA_PARAM_Route, flags, param);
	if (rc < 0) {
		pw_log_error("route write failed dev=%p index=%u",
				out->route.dev, out->route.index);
		return -EIO;
	}

	out->route.written = amp;
	return 0;
}

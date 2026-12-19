/* The control side of the maemo mixer.
 *
 * The division of labour, in one sentence: the mixer mixes and the
 * hardware sets the level.
 *
 * The mixer sums its inputs and applies one software gain to the result.
 * That gain is kept at unity. It is not dead code and it is not to be
 * removed: it is the place a software residual will live when flat volume
 * comes back, and taking it out would mean rebuilding the path from
 * nothing rather than pointing it at something other than 1.0.
 *
 * The user's slider drives the codec. The chain is
 *
 *   applet writes x-maemo.volume.target (0..65536, cubic)
 *     -> amplitude
 *     -> rung of the device's ladder
 *     -> the hardware step that carries that rung
 *     -> that step's amplitude, written to the ALSA route
 *
 * so the loudness the user sets is the loudness the amplifier produces,
 * with nothing multiplied in software on the way. Writing the route is
 * also what persists the level per device: the route store is what makes
 * the handset come back at the level the user left it on.
 *
 * This module owns:
 *   - the mixer node, created here so there is always a sink for streams
 *     to land in whatever the physical device turns out to be;
 *   - the ladder, which is what makes the slider a ladder of discrete
 *     rungs rather than a linear factor;
 *   - the user's target, and the route write it turns into.
 *
 * What it deliberately does not do: per-stream gain, ducking, and any
 * timing that aims a hardware write at a particular audio frame. Those
 * belong to flat volume and will come back as their own change, on top of
 * a base that mixes and follows the slider.
 *
 * This module creates and owns a metadata namespace of its own
 * (x-maemo-mix) rather than listening on "default": a pw_impl_metadata
 * listener on the daemon's default metadata SIGSEGVs in
 * pw_global_update_permissions() when the next client connects. The
 * routing policy binds this namespace and will not act until it exists.
 *
 * The applet's target is read the other way round, as a client: the
 * "default" namespace belongs to the session manager and is relayed by
 * module-metadata, so it is bound over a connection to our own daemon.
 * That is what connect_to_self() is for.
 *
 * Module args:
 *   tuning.default          required; the CSV ladder used when a node
 *                           publishes no curve of its own
 *   tuning.default.incall   the same, for when a call is up; optional,
 *                           and falls back to the ordinary ladder
 *   vsink.enable            create the mixer node (off by default, so a
 *                           half-configured stack fails loudly)
 *   vsink.name              node.name for it; default "maemo_mixer"
 *   route.channels          values to write per route channel; default 2
 *   save                    ask WirePlumber to persist the level against
 *                           the device; default true
 *   debug                   verbose logging; default on
 */

#include "maemo-mix-internal.h"

static void mixer_hold_property(struct output *out, bool hold);

/* Let the graph go only if nothing is playing.
 *
 * The hold exists to keep the mixer cycling when nothing else would drive
 * the graph -- a notification on a silent machine. When a stream is
 * running the graph is driven anyway, so the hold is not what keeps the
 * mixer scheduled, and dropping it is pure cost: every change of that
 * property makes the core recalculate the graph, and a recalculation is
 * the scheduler re-deciding who runs when, which is exactly the wrong
 * thing to do in the same instant as a codec write. */
void hold_update(struct output *out);


/* ---- the level ---- */

/* Hand a software gain to the mixer.
 *
 * Called with 1.0 and nothing else, for now. The level the user hears is
 * produced by the codec, not by multiplying samples here, so this stays
 * at unity -- but the call and the path through the mixer stay in place,
 * because that path is where the software residual goes when flat volume
 * returns. Removing it now would mean rebuilding it rather than repointing
 * it, and the point of this commit is to be a base, not a demolition.
 *
 * A param on the node rather than a value in some side channel: the node
 * already has SPA_PARAM_Props with a volume, that is what a volume is
 * for, and anything else would be a second answer to a question the node
 * already answers. */
void set_level(struct output *out, float volume)
{
	struct impl *impl = out->impl;
	/* This goes to the mixer through the private gain, not through the
	 * node's volume param: that param is what pipewire-pulse exports as
	 * the sink volume, so writing it announces a change the user never
	 * made and the volume applet duly wakes up for it. */
	if (out->sink.mixer == NULL)
		return;

	maemo_vol_state_set_aux(&out->vstate, volume);

	if (impl->debug)
		pw_log_info("level: %f (slider rung %d)",
			(double) volume, impl->slider_step);
}

/* The bottom of the slider is silence, and silence is a software gain.
 *
 * It cannot be a hardware step: the quietest thing the ladder can ask for
 * is around -40 dB, which is still music through a speaker, and an output
 * with no element to write, Bluetooth or HDMI, has no bottom at all. The
 * mixer ramps whatever it is given, so arriving at silence is not a click.
 *
 * While an absolute stream plays the node stays at unity and the duck
 * carries the silence instead, because the notification is meant to be
 * heard and a zero node gain would take it away as well. */
void apply_silence(struct output *out)
{
	struct impl *impl = out->impl;
	bool silent = maemo_vol_map_is_silence(out->map, impl->slider_step);
	bool abs = vol_loadb(&out->boost.active);

	set_level(out, (silent && !abs) ? 0.0f : 1.0f);
}

/* ---- the ladder ---- */


/* The curve in force: the one announced on the output sink, then the one
 * parked on our own node, then the fallback from the module args. */
struct pw_impl_node *find_sink_node(struct output *out);
static void ensure_mixer_node(struct output *o);



/* ---- the hardware ---- */






/* Put a level on the codec.
 *
 * One value per channel, all equal: this is the output route of the
 * device the user is listening through, and there is one user volume.
 *
 * `save` asks WirePlumber to persist it against the device, which is what
 * makes the handset come back at the level the user left it on rather
 * than at the compiled-in default. */
struct stream {
	struct spa_list link;	/* on impl->streams */
	struct impl *impl;
	struct pw_impl_node *node;
	struct spa_hook listener;

	/* The output this stream belongs to, which is the output whose mixer
	 * or sink it is linked to and not the output the module happens to
	 * consider current: a click on the built-in speaker while music plays
	 * over the headset has to duck the speaker and leave the headset
	 * alone. NULL until the stream has a target to be matched. */
	struct output *out;

	bool absolute;
	bool running;
};

static void stream_apply(struct stream *st);
static bool resolve_peer(struct output *out, uint32_t pid,
		struct maemo_port_data *data);
static void retry_peers(struct output *out);
static void stream_add(struct impl *impl, struct pw_impl_node *node);
static void port_published(void *user_data, uint32_t peer_id,
		struct maemo_port_data *data);
static struct stream *stream_for_peer(struct impl *impl, uint32_t peer_id);
static void duck_publish(struct output *out);



































/* Hand the level back to the applet, as a property on the node.
 *
 * The applet reads the level from the sink node's properties and writes
 * the user's choice to metadata -- read from the node, write to the bus.
 * That asymmetry is the whole reason this function has to exist: on a
 * fresh daemon the metadata key is absent (it lives in the session
 * manager, which is not persisted) while the hardware level is, restored
 * per device by the route store. So the side that can read the hardware
 * has to publish to the side that has to show it, or the slider opens at
 * wherever it was left and the codec sits somewhere else entirely.
 *
 * Written back as a perceptual step, the inverse of the cube applied on
 * the way in, so the applet and this module are working in the same
 * units without either converting behind the other's back.
 *
 * A skip when nothing changed: updating properties broadcasts the node's
 * whole property set, so doing it on every recompute would be loud. */
static void publish_target_on(struct impl *impl, struct pw_impl_node *node)
{
	if (impl->out == NULL)
		return;
	const char *cur;
	char text[16];
	long want;
	float amp;

	if (node == NULL || impl->out == NULL || impl->out->map == NULL ||
	    impl->slider_step < 0)
		return;

	amp = maemo_vol_map_virtual(impl->out->map, (unsigned) impl->slider_step);
	if (amp < 0.0f)
		amp = 0.0f;
	if (amp > 1.0f)
		amp = 1.0f;

	want = (long) (cbrt((double) amp) * 65536.0 + 0.5);

	cur = pw_properties_get(pw_impl_node_get_properties(node), APP_TARGET_KEY);
	if (cur != NULL) {
		long have = 0;
		if (sscanf(cur, "%ld", &have) == 1 && have == want)
			return;
	}

	snprintf(text, sizeof(text), "%ld", want);
	{
		struct spa_dict_item one = SPA_DICT_ITEM(APP_TARGET_KEY, text);
		struct spa_dict dict = SPA_DICT(&one, 1);
		pw_impl_node_update_properties(node, &dict);
	}

	if (impl->debug)
		pw_log_info("published target %s (rung %d, amp %.4f)",
				text, impl->slider_step, (double) amp);
}

void publish_target(struct output *out)
{
	struct impl *impl = out->impl;
	publish_target_on(impl, find_sink_node(out));
}

/* ---- the user's slider ---- */

/* The applet writes a 0..65536 integer. The mapping to amplitude is the
 * perceptual one Fremantle used -- a cube, so equal steps of the slider
 * are equal steps of loudness -- and the result is then quantised to the
 * ladder, because the slider has rungs and not a continuum.
 *
 * Quantising rather than passing the raw factor through is the point: it
 * means the level the user sees, the level the mixer applies and the
 * level any later reader reports are all the same rung, so nothing has
 * to agree with anything else after the fact. */
void reread_target(struct output *out);




/* ---- the applet's metadata ---- */

/* Everything this callback does -- resolving the ladder, writing the ALSA
 * route, publishing the level back onto the node -- belongs to the main
 * loop, so it runs here and nowhere else.
 *
 * An earlier version hopped to the data loop first. That was inherited
 * from a design where a slider move also had to arm a hardware write
 * against the audio clock, and it is fatal now: reread_target ends in
 * pw_impl_node_update_properties and pw_impl_device_set_param, and
 * updating a node's properties off the main loop has the protocol
 * marshalling a node info change to clients while the node is being
 * changed under it. It takes a while to show up, and when it does it is a
 * memcpy to a small integer.
 *
 * The subject is not a gate. It is logged, and that is all:
 *
 *   - There is one user volume. Maemo has a single slider on a single
 *     output path, and every stream goes through the mixer regardless of
 *     which device is active. There is no secondary output with its own
 *     level to protect.
 *   - Per-device volume memory is the applet's job. It keeps its own
 *     per-sink tables and hands us the level for whatever it currently
 *     considers the sink.
 *   - The key is namespaced (x-maemo.volume.target), so a collision with
 *     unrelated metadata cannot happen.
 *
 * Gating here would also be unreliable: the applet's bound sink, our own
 * node and WirePlumber's default are ids that can lag each other by an
 * event or two, and the default legitimately moves between built-in and
 * Bluetooth. Any lag would drop a write.
 */
/* Which output a metadata subject belongs to.
 *
 * The subject is a node id and each mixer knows its own, so with per-output
 * mixers this is the lookup that decides which card's level the applet is
 * moving. One output today, and a subject that does not match is logged
 * rather than rejected, because there is one user volume and the applet may
 * legitimately be looking at the announced sink instead of our mixer.
 */
static struct output *output_for_node(struct impl *impl, uint32_t subject)
{
	(void) subject;
	return impl->out;
}

static int on_app_md_property(void *data, uint32_t subject,
		const char *key, const char *type, const char *value)
{
	struct impl *impl = data;
	(void) subject;

	if (impl->out == NULL)
		return 0;

	(void) type;

	if (key == NULL || value == NULL)
		return 0;
	if (strcmp(key, APP_TARGET_KEY) != 0)
		return 0;

	if (impl->debug)
		pw_log_info("the user asked for %s on subject %u", value, subject);

	if (impl->out == NULL || subject != impl->out->sink.bound_id)
		pw_log_debug("target from subject=%u (mixer=%u) -- applied "
				"anyway; one user volume",
				subject,
				impl->out ? impl->out->sink.bound_id : 0);

	free(impl->app_target);
	impl->app_target = value != NULL ? strdup(value) : NULL;
	if (value != NULL && impl->app_target == NULL)
		pw_log_error("out of memory remembering the level the user asked for");
	{
		struct output *o = output_for_node(impl, subject);

		/* The user has named a level, which is a level known whatever
		 * the node says, and the curve goes up with it. */
		if (o != NULL)
			o->level_known = true;
		reread_target(o);
	}
	return 0;
}

static const struct pw_metadata_events app_md_events = {
	PW_VERSION_METADATA_EVENTS,
	.property = on_app_md_property,
};

static void on_self_registry_global(void *data, uint32_t id,
		uint32_t permissions, const char *type, uint32_t version,
		const struct spa_dict *props)
{
	struct impl *impl = data;
	const char *name;

	(void) permissions;

	/* A card appearing is what creates an output, and this is the
	 * listener that sees globals on our own registry. */
	if (type != NULL && strcmp(type, PW_TYPE_INTERFACE_Device) == 0) {
		outputs_sync(impl);
		return;
	}

	/* A sink node appearing for a card we know is the sign that the card
	 * can actually be played on, which is the same question the policy
	 * answers later, asked earlier and by someone who cannot be wrong.
	 * The mixer for that card is created now rather than at the
	 * announcement; see ensure_mixer_node(). */
	if (type != NULL && strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
		const char *mc = props ? spa_dict_lookup(props, PW_KEY_MEDIA_CLASS) : NULL;
		const char *dev = props ? spa_dict_lookup(props, PW_KEY_DEVICE_ID) : NULL;
		struct output *o;

		if (mc == NULL || strcmp(mc, "Audio/Sink") != 0 || dev == NULL)
			return;

		spa_list_for_each(o, &impl->outputs, link) {
			struct pw_global *g;
			char id[32];

			if (o->card_dev == NULL || o->sink.mixer != NULL)
				continue;
			/* A node's device.id is the global id of the device it
			 * belongs to, not a property the device carries, so
			 * this is the comparison and not a property lookup. */
			g = pw_impl_device_get_global(o->card_dev);
			if (g == NULL)
				continue;
			snprintf(id, sizeof(id), "%u", pw_global_get_id(g));
			if (strcmp(id, dev) == 0) {
				pw_log_info("a sink appeared for %s; creating its mixer",
						o->mixer_name);
				ensure_mixer_node(o);
			}
		}
		return;
	}

	if (type == NULL || strcmp(type, PW_TYPE_INTERFACE_Metadata) != 0)
		return;

	name = props ? spa_dict_lookup(props, "metadata.name") : NULL;
	if (name == NULL || strcmp(name, APP_METADATA_NAME) != 0)
		return;
	if (impl->app_md != NULL)
		return;

	impl->app_md = pw_registry_bind(impl->self_registry, id, type,
			version, 0);
	if (impl->app_md == NULL) {
		pw_log_warn("could not bind metadata '%s'", name);
		return;
	}

	pw_metadata_add_listener(impl->app_md, &impl->app_md_hook,
			&app_md_events, impl);

	pw_log_info("watching metadata '%s' for the user's target", name);
}

static const struct pw_registry_events self_registry_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = on_self_registry_global,
};

static void connect_to_self(struct impl *impl)
{
	impl->self_core = pw_context_connect(impl->ctx, NULL, 0);
	if (impl->self_core == NULL) {
		pw_log_warn("could not connect to our own daemon; the "
			    "user's target will not be read");
		return;
	}

	impl->self_registry = pw_core_get_registry(impl->self_core,
			PW_VERSION_REGISTRY, 0);
	if (impl->self_registry == NULL) {
		pw_log_warn("could not get a registry; the user's target "
			    "will not be read");
		return;
	}

	pw_registry_add_listener(impl->self_registry,
			&impl->self_registry_hook,
			&self_registry_events, impl);
}


/* The output sink in force, or NULL until the routing policy names one.
 *
 * Both the curve and the level belong here and nowhere else. They are
 * properties of the output: the ladder is that amplifier's response and
 * the codec's steps, and the level is that device's restored position.
 * Our mixer node is the wrong place for either -- it is device
 * independent and outlives every device, so a ladder on it would be a
 * curve belonging to no hardware, and it would go stale the moment a
 * second output appeared. */
struct sink_find {
	const char *name;
	struct pw_impl_node *node;
};

/* Return 0 to keep walking, non-zero to stop; see pw_context_for_each_global. */
static int sink_name_match(void *data, struct pw_global *global)
{
	struct sink_find *f = data;
	struct pw_impl_node *node;
	const struct pw_properties *p;

	if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
		return 0;

	node = (struct pw_impl_node *) pw_global_get_object(global);
	if (node == NULL)
		return 0;

	p = pw_impl_node_get_properties(node);
	if (p == NULL)
		return 0;

	if (!spa_streq(pw_properties_get(p, PW_KEY_NODE_NAME) ?: "", f->name))
		return 0;

	f->node = node;
	return 1;
}

/* The sink node named by the last announcement, looked up now rather than
 * remembered. Returns NULL if it is not present at the moment. */
/* Publish the graph hold on the mixer node.
 *
 * The mixer used to do this itself when it noticed the hold, from its
 * process() callback. That made the core walk the graph in the realtime
 * thread, and a graph walk there ends with protocol-native aborting on
 * "impl_ext_end_resource called from wrong context". The walk must be
 * requested from the main loop, and the decision was always ours anyway:
 * we raise the hold when a codec change is due and drop it when the write
 * has landed.
 *
 * Setting the property here is also earlier than the mixer noticing it,
 * which was up to a quantum late -- the hold is in place before the cycle
 * that needs it rather than after it. */
/* The hold follows the streams, not the queue.
 *
 * node.always-process is what keeps the graph cycling when nothing else
 * would drive it, and the case that matters is not a silent machine -- it
 * is a machine with a stream running whose links are being torn down and
 * rebuilt around a notification. Measured: with a music stream running,
 * the ALSA sink received nothing for eighty milliseconds, the ring drained
 * to thirty-four frames, and the underrun rebuilt the stream under a
 * codec write that had been armed on the old geometry.
 *
 * So: hold while any stream runs, release only when none do. The property
 * write is skipped when the value is unchanged, so this costs a
 * recalculation on a real transition and nothing otherwise. */
struct hold_req {
	uint32_t out_id;
	uint32_t clear_owed;
};

static int hold_update_invoke(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	struct impl *impl = user_data;
	const struct hold_req *r = data;
	struct output *out;

	(void) loop; (void) async; (void) seq;
	if (size != sizeof(*r))
		return -EINVAL;

	out = output_lookup(impl, r->out_id);
	if (out == NULL)
		return 0;

	if (r->clear_owed)
		vol_storeb(&out->sink.owe_release, false);
	hold_update(out);
	return 0;
}

/* Recompute the hold from a thread that is not the main loop.
 *
 * The hold is a node property, and a property write marshals an info change
 * to every protocol client, which is main-loop work and asserts if it is
 * done elsewhere -- on the device it did assert, from the codec thread, in
 * pw_impl_node_update_properties(). So the thread that owes the change says
 * so on the main loop instead of doing it itself.
 *
 * It does not wait, and the direction matters. Everything the codec thread
 * asks for here is a release: the acquire is already synchronous on the main
 * loop, in duck_publish(), which sets owe_release and recomputes the hold
 * when it sees an absolute stream running -- before the mixer's cycle can
 * arm anything, so the hold is in place before a deadline exists. What comes
 * from the codec thread is only "the release is in the codec's own queue
 * now, the graph is no longer needed to meet it", and a release that lands a
 * main-loop iteration late costs a few extra cycles and nothing else.
 * Waiting was the dangerous half: it made the realtime thread depend on a
 * loop that may be deep in graph work, which is the one edge a deadlock
 * needs, and it wrote owe_release -- a flag the main loop also sets -- from
 * the wrong thread to do it.
 *
 * Deferred means the output can be gone when this lands: output_stop()
 * joins the codec thread, but a request queued before the join is still in
 * the deferred list when output_free() runs. Hence the id, and hence the
 * request is dropped rather than followed.
 */
void hold_update_async(struct output *out, bool clear_owed)
{
	struct impl *impl = out->impl;
	struct spa_loop *loop = pw_context_get_main_loop(impl->ctx)->loop;
	struct hold_req r = { out->id, clear_owed ? 1u : 0u };

	spa_loop_invoke(loop, hold_update_invoke, 0, &r, sizeof(r), false, impl);
}

void hold_update(struct output *out)
{
	bool hold = out->n_running > 0 || vol_loadb(&out->sink.owe_release);
	mixer_hold_property(out, hold);
}

/* What a deferred request from the codec thread resolves its target with.
 * The codec thread is joined in output_stop(), but a request it queued
 * before the join is still in the main loop's deferred list, and
 * output_free() runs right after the join -- so the request carries an id
 * and is dropped when no live output answers to it. Ids are never reused,
 * so a stale id cannot be mistaken for a new output. */
struct output *output_lookup(struct impl *impl, uint32_t id)
{
	struct output *o;

	if (id == 0)
		return NULL;

	spa_list_for_each(o, &impl->outputs, link)
		if (o->id == id)
			return o;
	return NULL;
}

static void mixer_hold_property(struct output *out, bool hold)
{
	struct pw_properties *props;

	if (out->sink.mixer == NULL || out->sink.hold == hold)
		return;

	out->sink.hold = hold;
	props = pw_properties_new(PW_KEY_NODE_ALWAYS_PROCESS,
			hold ? "true" : "false",
			PW_KEY_NODE_RELIABLE, "true", NULL);
	pw_impl_node_update_properties(out->sink.mixer, &props->dict);
	pw_properties_free(props);
}

/* The sink node this output's level belongs to, which is a device sink and
 * not our mixer: the policy announces the curve and the sync flag on it.
 * Takes the output rather than the module because during an adoption the
 * output being prepared is not yet the current one, and reading the current
 * one there is reading NULL. */
struct pw_impl_node *find_sink_node(struct output *out)
{
	struct sink_find f = { out->sink.name, NULL };

	if (out->sink.name[0] == '\0')
		return NULL;

	pw_context_for_each_global(out->impl->ctx, sink_name_match, &f);
	return f.node;
}

/* The distance the output sink declares for its own hardware, in
 * nanoseconds, read live out of the node's Latency param.
 *
 * Only an output with no hardware stage to aim at needs it. An ALSA sink
 * puts its distance on the graph clock, which is what the mixer already
 * reads, and its Latency param is a token; a Bluetooth sink does the
 * opposite, it reports clock.delay 0 and puts the whole distance here --
 * packet delay plus codec delay plus transport delay, which is how far a
 * sample is from the headset's DAC and therefore when a gain change has to
 * arrive to cover it.
 *
 * Read on demand and never remembered, because the number belongs to the
 * transport and not to the node: a codec switch or a headset that resizes
 * its own buffer moves it mid-session, and BlueZ says nothing when it does.
 * The read is a synchronous in-process param enumeration and this runs on
 * the main loop, which is the loop the sink node lives in.
 *
 * The param also reads zero before the transport exists at all, so zero is
 * reported as "nothing declared" and the edge takes the plain now it used
 * to rather than an aim of zero, which would be a deadline in 1970. */
struct lat_read {
	int64_t ns;
};

static void latency_result(void *data, int seq, int res, uint32_t id,
			   const void *retval)
{
	struct lat_read *r = data;
	const struct spa_result_node_params *p = retval;
	const struct spa_pod_prop *prop;
	int64_t v;

	(void) seq;

	if (res != 0 || id != SPA_RESULT_TYPE_NODE_PARAMS || p == NULL)
		return;
	if (p->id != SPA_PARAM_Latency || p->param == NULL)
		return;

	prop = spa_pod_find_prop(p->param, NULL, SPA_PARAM_LATENCY_maxNs);
	if (prop == NULL)
		prop = spa_pod_find_prop(p->param, NULL, SPA_PARAM_LATENCY_minNs);
	if (prop == NULL)
		return;
	if (spa_pod_get_long(&prop->value, &v) < 0)
		return;
	if (v > r->ns)
		r->ns = v;
}

/* Refresh the sink's declared distance into the output.
 *
 * Called from the control loop, never from the codec thread: on a Bluetooth
 * sink the node belongs to a client and reading a param from it is a
 * synchronous trip to another process, which is a stall in a realtime thread
 * and an assertion in some implementations. The value is only ever a number
 * afterwards, and the deadline arithmetic reads the number.
 */
void latency_refresh(struct output *out)
{
	int64_t ns = 0;

	if (read_declared_latency(out, &ns) == 0)
		__atomic_store_n(&out->sink.declared_lat_ns, ns, __ATOMIC_RELAXED);
}

int read_declared_latency(struct output *out, int64_t *ns)
{
	static const struct spa_node_events events = {
		SPA_VERSION_NODE_EVENTS,
		.result = latency_result,
	};
	struct pw_impl_node *sn = find_sink_node(out);
	struct spa_node *node;
	struct lat_read r = { 0 };
	struct spa_hook l;

	if (sn == NULL)
		return -ENOENT;

	node = pw_impl_node_get_implementation(sn);
	if (node == NULL)
		return -ENOENT;

	spa_node_add_listener(node, &l, &events, &r);
	/* max = 1, not 0: a client node's implementation refuses a zero
	 * count where the SPA core reads it as unlimited. */
	spa_node_enum_params(node, 0, SPA_PARAM_Latency, 0, 1, NULL);
	spa_hook_remove(&l);

	if (r.ns <= 0)
		return -ENOENT;

	*ns = r.ns;
	return 0;
}

void read_sync_flag(struct output *out)
{
	struct impl *impl = out->impl;
	struct pw_impl_node *sn = find_sink_node(out);
	const struct pw_properties *p;
	const char *v;
	bool sync = false;

	if (sn == NULL)
		return;

	p = pw_impl_node_get_properties(sn);
	if (p == NULL)
		return;

	v = pw_properties_get(p, "x-maemo.volume.sync");
	if (v != NULL)
		sync = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);

	if (sync != vol_loadb(&out->sink.sync)) {
		vol_storeb(&out->sink.sync, sync);
		pw_log_info("sink '%s' %s a synchronisable hardware stage; codec writes %s",
				out->sink.name, sync ? "advertises" : "does not advertise",
				sync ? "are queued and aimed" : "are not aimed");
	}

	/* Margins belong to the output, not to the module: what a release has
	 * to wait out is that device's buffer and control path, and a global
	 * value can only be the least common denominator of every output that
	 * might be connected. Declared per node the way the ladder is, and
	 * falling back to the module arguments when the node says nothing. */
	v = pw_properties_get(p, "x-maemo.volume.raise-margin-usec");
	vol_storei64(&out->sink.raise_margin_ns, v != NULL ? strtoll(v, NULL, 10) * 1000
						 : impl->raise_margin_default);
	v = pw_properties_get(p, "x-maemo.volume.lower-margin-usec");
	vol_storei64(&out->sink.lower_margin_ns, v != NULL ? strtoll(v, NULL, 10) * 1000
						 : impl->lower_margin_default);

	pw_log_info("sink '%s' margins: raise %lld us, lower %lld us%s",
			out->sink.name,
			(long long) (vol_loadi64(&out->sink.raise_margin_ns) / 1000),
			(long long) (vol_loadi64(&out->sink.lower_margin_ns) / 1000),
			(pw_properties_get(p, "x-maemo.volume.raise-margin-usec") ||
			 pw_properties_get(p, "x-maemo.volume.lower-margin-usec"))
			? "" : " (module default)");
}

void publish_sink_props(struct output *out)
{
	struct impl *impl = out->impl;
	struct pw_impl_node *node = find_sink_node(out);

	/* No curve before a level.
	 *
	 * The applet greys the slider until a ladder arrives and takes that
	 * literally, so a curve published for an output whose level is not
	 * known is a control ready to move the hardware to a rung nobody
	 * chose. The level comes off the route underneath, adopted in
	 * adopt_route_level(), and that path comes back through here, so the
	 * curve and the number that gives it meaning appear together. */
	if (!out->level_known) {
		if (impl->debug)
			pw_log_info("no level on '%s' yet; holding the ladder back",
				    out->sink.name);
		return;
	}

	publish_tuning_on(out, node);
	publish_target_on(impl, node);
}

/* ------------------------------------------------------------------------
 * The distance the output sink declares for itself.
 *
 * Two backends answer "how far is the point where my volume takes effect"
 * in two different places. ALSA publishes clock.delay on the graph clock
 * and a token port latency; BlueZ publishes clock.delay = 0 and puts the
 * whole distance on the port Latency param -- measured on this rig,
 * 145.19 ms declared and 0 on the clock, against 114-118 ms of real ALSA
 * distance. A deadline that reads only the clock is therefore correct on
 * one backend and a full pipeline depth early on the other.
 *
 * Read here and logged; nothing is aimed at it yet.
 *
 * A listener rather than a one-shot read, because the number is a property
 * of the codec and buffer configuration: SBC versus AAC, or a headset that
 * changes its own buffer, moves it during a session. A value read once at
 * route announcement would be a stale constant wearing the look of a
 * measurement.
 */







/* ---- sinks appearing ---- */

/* A device sink is recreated whenever the card profile changes, the port
 * switches, or the ALSA device is re-enumerated, and a fresh node carries
 * only what the monitor rules put on it. If the routing announcement
 * landed on the previous incarnation, the new node has no curve -- and a
 * sink with no curve gives the applet nothing to map a slider position
 * to, so the control goes grey with the audio path perfectly healthy.
 *
 * So every Audio/Sink that appears is offered the fallback curve and the
 * current level. Both are skipped when the node already carries them,
 * which is what lets a per-device rule win: a monitor that gave this
 * output a curve of its own keeps it, and this only fills holes.
 *
 * Matching is on node.name, not on the announced id, because a recreated
 * sink gets a new id and the announcement for it may not have arrived
 * yet -- and the applet is already looking at the new node. */

/* ---- the other outputs ---- */

/* A card is something we can make an output for when it has a name of its
 * own to derive a mixer name from and it is not the card the announcement
 * bound. That second test is what keeps the built-in from being made twice,
 * once as the announced output and once here. */
static bool card_is_output_candidate(struct impl *impl, struct pw_impl_device *dev,
		const char *dev_name)
{
	struct output *o;

	if (dev_name == NULL || strchr(dev_name, '.') == NULL)
		return false;

	spa_list_for_each(o, &impl->outputs, link) {
		if (o->card_dev == dev)
			return false;
	}
	return true;
}

struct card_walk {
	struct impl *impl;
	struct pw_impl_device *found[8];
	uint32_t n_found;
};

static int card_walk_cb(void *data, struct pw_global *global)
{
	struct card_walk *w = data;
	struct pw_impl_device *dev;
	const struct pw_properties *p;

	if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Device))
		return 0;

	dev = (struct pw_impl_device *) pw_global_get_object(global);
	if (dev == NULL)
		return 0;

	p = pw_impl_device_get_properties(dev);
	if (p == NULL)
		return 0;

	if (!card_is_output_candidate(w->impl, dev, pw_properties_get(p, "device.name")))
		return 0;

	if (w->n_found < sizeof(w->found)/sizeof(w->found[0]))
		w->found[w->n_found++] = dev;
	return 0;
}

/* Stop everything that can come back through a callback once this output is
 * gone, in the order that makes each of them impossible afterwards.
 *
 * The mixer asks first, because an arm or a publish naming a freed output is
 * a callback into memory nobody owns. Then the thread that writes the codec,
 * which needs its loop and its timer gone only after it has joined, then the
 * ALSA handle it writes through, then the hooks that name a device and a
 * route dying with the output, then the port references the mixer handed us.
 */
static void output_stop(struct output *o)
{
	struct impl *impl = o->impl;

	maemo_vol_state_arm(&o->vstate, NULL, NULL, NULL);
	maemo_vol_state_attach(&o->vstate, NULL, NULL);

	if (o->codec.thr) {
		vol_storeb(&o->codec.running, false);
		spa_loop_invoke(o->codec.loop, rt_wake_cb, 0, NULL, 0, false, o);
		spa_thread_utils_join(o->codec.tu, o->codec.thr, NULL);
		o->codec.thr = NULL;
	}
	if (o->codec.pwloop) {
		if (o->codec.timer_added) {
			pw_loop_lock(o->codec.pwloop);
			spa_loop_remove_source(o->codec.loop, &o->codec.timer);
			pw_loop_unlock(o->codec.pwloop);
			close(o->codec.timer.fd);
			o->codec.timer_added = false;
		}
		pw_loop_destroy(o->codec.pwloop);
		o->codec.pwloop = NULL;
		o->codec.loop = NULL;
	}
	if (o->codec.hw_timer) {
		pw_loop_destroy_source(pw_context_get_main_loop(impl->ctx),
				o->codec.hw_timer);
		o->codec.hw_timer = NULL;
	}
	rt_ctl_close(o);

	/* A hook is removed only for a device we still hold a pointer to. The
	 * destroy event of a device clears that pointer and removes the hook
	 * itself, so a pointer still set means the device is alive and its
	 * list head is writable; removing a hook whose device has gone is a
	 * write into freed memory, which is what the first version of this
	 * did under valgrind. The route device is not necessarily the card
	 * device, so the two are tested separately. */
	if (o->card_dev != NULL)
		spa_hook_remove(&o->card_dev_hook);
	if (o->route.dev != NULL) {
		spa_hook_remove(&o->route.dev_hook);
		spa_hook_remove(&o->route.dev_info_hook);
	}
	while (o->n_peers > 0) {
		o->n_peers--;
		maemo_port_data_unref(o->peers[o->n_peers].data);
		o->peers[o->n_peers].peer_id = 0;
	}
}

static void output_free(struct output *o)
{
	struct impl *impl = o->impl;
	struct stream *st;
	struct pw_impl_node *node = o->sink.mixer;

	/* Off the list before anything that can call back. Destroying the mixer
	 * node re-enters the global handlers, and one of them can announce a
	 * route, and an announcement reconciles the outputs -- which would find
	 * this one still linked, free it, and hand the half-torn-down shell
	 * back to this walk. Nothing may be reachable while it is being taken
	 * apart. */
	o->enumerated = false;
	spa_list_remove(&o->link);

	/* The current pointer goes now, not after the node destroy: destroying
	 * the node re-enters the global handlers, a route announcement can
	 * arrive there, and an announcement that cannot find this output falls
	 * back to impl->out and would build a mixer on an output that is being
	 * taken apart. If another card is still here the slider belongs to it
	 * now, which is also the promotion nothing else does.
	 *
	 * Which one is not a matter of list order. An output whose device has
	 * been destroyed is still on the list until outputs_sync() gets to it
	 * -- on_card_dev_destroy() only marks it -- so the first entry can be a
	 * shell with no card to write to, and a mixer built on that is a codec
	 * raise with nothing to lower it.
	 *
	 * The output's own card is the liveness test. A live route.dev is
	 * weaker evidence, not equal evidence: output_for_device() can hand the
	 * current output a device that has no output of its own, so a stale
	 * route pointer can belong to an output whose card is gone and is about
	 * to be freed. So: an output with its own card and a mixer wins outright,
	 * then an output with its own card, then an output with only a live
	 * route and a mixer, and nothing at all if none of those exist -- the
	 * next announcement then adopts, which is the authoritative answer
	 * anyway. */
	if (impl->out == o) {
		struct output *own = NULL, *route = NULL, *x;

		spa_list_for_each(x, &impl->outputs, link) {
			if (x->card_dev != NULL) {
				if (x->sink.mixer != NULL) {
					own = x;
					break;
				}
				if (own == NULL)
					own = x;
			} else if (x->route.dev != NULL && x->sink.mixer != NULL
					&& route == NULL) {
				route = x;
			}
		}
		impl->out = own != NULL ? own : route;

		/* The level the user asked for was asked for the output that
		 * is going away. Carrying it over is the Bluetooth slider
		 * value landing on the built-in card, which is why it is
		 * dropped here and not only on the announcement that follows:
		 * reconciling before the announcement has already promoted
		 * this output, so the announcement sees no change of output
		 * and would keep the carried target. With nothing carried,
		 * the announcement adopts what the new card actually holds,
		 * the same as any other output switch. */
		free(impl->app_target);
		impl->app_target = NULL;
	}

	/* The node goes before anything it can reach is taken away: a mix
	 * handle still running holds a pointer to this output's state, so the
	 * node has to be gone before the thread, the loop and the state are. */
	o->sink.mixer = NULL;
	if (node != NULL)
		pw_impl_node_destroy(node);

	output_stop(o);

	/* Only now. output_stop() removes the card hook when there is a card
	 * device to remove it from, and nulling the pointer first left the hook
	 * linked into a live device's list when the device outlived the output --
	 * harmless on this shutdown, where the card has already destroyed its
	 * own hook, and a use-after-free on an unload or an embedding host where
	 * the context and the device are still there. The output is off
	 * impl->outputs by now, so nothing can find it in the meantime. */
	o->card_dev = NULL;

	/* Nothing may still name this output. The module's current pointer and
	 * every stream's owner are the two that outlive a card: a stream is
	 * destroyed when its node goes, which is not when the card goes, and
	 * the module dereferences its current output from half its handlers. */
	spa_list_for_each(st, &impl->streams, link)
		if (st->out == o)
			st->out = NULL;


	maemo_route_port_watches_clear(o);
	if (o->ladder_cache != NULL)
		maemo_ladder_cache_free(o->ladder_cache);
	pw_log_info("output for %s gone", o->sink.mixer_name);
	free(o);
}

/* The card an enumerated output belonged to is gone. Like the announced
 * device's handler this only unlinks and marks, the output itself is freed
 * by outputs_sync() outside the device's own event walk. */
static void on_card_dev_destroy(void *data)
{
	struct output *o = data;

	o->card_dev = NULL;
	spa_hook_remove(&o->card_dev_hook);
}

static const struct pw_impl_device_events card_dev_events = {
	PW_VERSION_IMPL_DEVICE_EVENTS,
	.destroy = on_card_dev_destroy,
};

/* Make an output for one card, its own mixer node named after the card and
 * its own volume state, so a level on this card is not a level on that one.
 * Nothing is announced to it, so it has no route, no control and no codec
 * thread, which is the state that says the plumbing works and shows what the
 * policy still owes. */
/* Make one output the current one: the slider, the level publication and
 * the duck all reach through impl->out, so handing it over is what makes
 * them follow the card the user is now heard on. */
/* The mixer node for an output, created at most once.
 *
 * Two things can bring it about: the routing policy announcing this card,
 * which is the ordering that used to be the only one, and a sink node for
 * the card appearing, which happens during startup and is what puts our
 * node inside the window where WirePlumber enumerates the nodes that
 * already exist rather than relying on it catching a live event, a path
 * that has been seen to drop one. */
static void ensure_mixer_node(struct output *o)
{
	struct impl *impl = o->impl;

	if (!impl->vsink_enable || o->sink.mixer != NULL)
		return;

	/* The mixer instances do not know which output they belong to and cannot
	 * find out, so the state is handed to them by address once the node and
	 * its ports exist; see maemo_route_handoff_state(). */

	if (create_virtual_sink(o, o->mixer_name) < 0) {
		pw_log_error("could not create a mixer for %s", o->mixer_name);
		return;
	}

	maemo_route_handoff_state(o);

	/* A mixer rebuilt under an active window has to re-state the level on
	 * the current control; the mixer takes the flag in its next cycle. */
	if (vol_loadb(&o->boost.active))
		maemo_vol_state_reassert(&o->vstate);

	/* The state this output publishes has to reach the mixer that is mixing
	 * it, and the way back from that mixer to this output's codec has to be
	 * armed against the main loop until the thread exists. Per state and
	 * per output: with a card live for each sink, a request from one mixer
	 * must never be delivered to whichever output the module happens to
	 * consider current. */
	maemo_vol_state_attach(&o->vstate, port_published, o);
	{
		struct pw_loop *ml = pw_context_get_main_loop(impl->ctx);
		maemo_vol_state_arm(&o->vstate, ml->loop, codec_request, o);
		/* The arm says who owns the queue and the flag has to agree: the
		 * main loop owns it from here until the codec thread and its timer
		 * are both up, which codec_thread_start() below settles. */
		vol_storeb_rel(&o->codec.owner_main, true);
	}

	/* The timer that meets a codec deadline belongs to the output whose
	 * queue it drains, so it is handed the output and not the module: a
	 * timer that resolved `the output` at expiry was draining whichever card
	 * the policy had chosen last, not the one that armed it.
	 *
	 * Only if the output does not already have one, because a card that
	 * goes off and comes back re-ensures its mixer and a second timer on the
	 * same queue would drain it twice. */
	if (o->codec.hw_timer == NULL)
		o->codec.hw_timer = pw_loop_add_timer(
				pw_context_get_main_loop(impl->ctx), hw_timer_cb, o);

	/* A thread only where there is a deadline to meet, which means a
	 * control this output can write. */
	if (!o->codec.running)
		codec_thread_start(o);
}

void output_adopt(struct impl *impl, struct output *o)
{
	if (o == NULL)
		return;

	/* Every output carries its own node, its own published state and its
	 * own way back to its own codec, so adoption is not a hand-over of
	 * machinery and nothing is retired on the way out. It only says which
	 * output the slider, the level publication and the route announcements
	 * belong to from now on.
	 *
	 * Retiring the previous output's node was the old single-mixer idea and
	 * it cost more than it bought: the card that stopped being current lost
	 * its sink, its hold state and its duck, so a click on the built-in
	 * speaker while music played over the headset had nothing to be
	 * ducked against. */
	ensure_mixer_node(o);

	impl->out = o;
}

static void output_new(struct impl *impl, struct pw_impl_device *dev)
{
	struct output *o;
	char card[64];

	o = calloc(1, sizeof(*o));
	if (o == NULL)
		return;
	o->id = ++impl->out_seq;

	o->impl = impl;
	o->card_dev = dev;
	o->enumerated = true;
	spa_list_init(&o->port_watches);

	/* The rung amplitude has to start at unity, not at zero: until a
	 * target arrives this is both the codec target and the duck, and a
	 * zero here would duck every normal stream to silence the first time
	 * a notification played. */
	o->codec.amp = 1.0f;
	o->boost.max = 1.0f;			/* until a ladder is announced */
	o->boost.restore = -1.0f;
	o->boost.restore_step = -1;
	o->boost.duck = -1.0f;
	o->boost.slider_during = false;
	o->route.written = -1.0f;
	o->route.channels = impl->default_channels;
	vol_storef(&o->codec.written, -1.0f);	/* never written; see the field */

	o->ladder_cache = maemo_ladder_cache_new();
	if (o->ladder_cache == NULL) {
		free(o);
		return;
	}

	vol_storei64(&o->sink.raise_margin_ns, impl->raise_margin_default);
	vol_storei64(&o->sink.lower_margin_ns, impl->lower_margin_default);
	maemo_vol_state_init(&o->vstate);

	maemo_card_name(dev, card, sizeof(card));
	snprintf(o->mixer_name, sizeof(o->mixer_name), "%s.%s",
			impl->vsink_prefix, card);

	/* No mixer node here, and the reason is not cosmetic: a mixer node is
	 * an Audio/Sink, so a node per card is a candidate per card in the
	 * default-sink election, and a stream that lands on a node with no
	 * route, no control and no codec thread raises the codec with nothing
	 * left to lower it, which is a click that never comes back down.
	 *
	 * The node comes when the card can actually be played on, which is an
	 * event and not a guess, a sink node for this device appearing, and it
	 * goes away with that node. A card that is off, an HDMI with nothing
	 * plugged into it, never offers a sink and so never gets a mixer. */
	pw_log_info("output for card %s: recorded as %s", card, o->mixer_name);

	pw_impl_device_add_listener(dev, &o->card_dev_hook, &card_dev_events, o);
	spa_list_append(&impl->outputs, &o->link);

	/* The first card to appear is the current output until an
	 * announcement says otherwise. "Current" only says which output the
	 * slider and the announcements belong to now. */
	if (impl->out == NULL)
		impl->out = o;
}

/* Reconcile the outputs with the cards that exist. Called after an
 * announcement, because that is when the announced card becomes known, and
 * whenever a device global appears. */
void outputs_sync(struct impl *impl)
{
	struct card_walk w = { .impl = impl };
	struct output *o, *tmp;
	uint32_t i;

	/* Only the enumerated ones: an output whose card device has gone is
	 * a shell with a thread and a handle and nothing to write to. The
	 * announced output is not special here either -- every output is
	 * heap allocated now, and impl->out is only a pointer to one of
	 * them, so it is cleared by output_free() rather than kept alive. */
	spa_list_for_each_safe(o, tmp, &impl->outputs, link) {
		if (o->enumerated && o->card_dev == NULL)
			output_free(o);
	}

	pw_context_for_each_global(impl->ctx, card_walk_cb, &w);
	for (i = 0; i < w.n_found; i++)
		output_new(impl, w.found[i]);
}

static void on_global_added(void *data, struct pw_global *global)
{
	struct impl *impl = data;
	struct pw_impl_node *node;
	const struct pw_properties *p;
	const char *klass;

	/* A card appearing is what creates an output, so this comes before
	 * any test on there being one, otherwise the first card never gets
	 * its mixer. */
	if (pw_global_is_type(global, PW_TYPE_INTERFACE_Device)) {
		outputs_sync(impl);
		return;
	}

	if (impl->out == NULL)
		return;

	/* Ports are globals too, and their global id is exactly the number
	 * the mixer later reports as the peer of a mix port. That is the
	 * whole identification: no private headers, no guessing from
	 * neighbouring ids, no reaching into a node's internals. */
	/* Ownership from the link, which is the rule.
	 *
	 * A link names both ends, the mixer on one side and the stream on the
	 * other, so this event answers "whose stream is this" without waiting
	 * for the mixer to tell us -- and we cannot wait for it, because a mix
	 * handle learns its peer before it is given the state to publish
	 * through, so a claim that depended on its publication would arrive
	 * after the thing it was meant to describe, or not at all.
	 */
	if (pw_global_is_type(global, PW_TYPE_INTERFACE_Link)) {
		struct pw_impl_link *lnk = pw_global_get_object(global);
		struct pw_impl_port *ip = lnk != NULL ?
			pw_impl_link_get_input(lnk) : NULL;
		struct pw_impl_port *op = lnk != NULL ?
			pw_impl_link_get_output(lnk) : NULL;
		struct pw_impl_node *mix = ip != NULL ?
			pw_impl_port_get_node(ip) : NULL;
		struct pw_impl_node *sn = op != NULL ?
			pw_impl_port_get_node(op) : NULL;
		struct output *o;

		if (mix == NULL || sn == NULL)
			return;

		spa_list_for_each(o, &impl->outputs, link) {
			struct stream *st;

			if (o->sink.mixer != mix)
				continue;
			spa_list_for_each(st, &impl->streams, link) {
				if (st->node != sn)
					continue;
				if (st->out != o) {
					st->out = o;
					pw_log_info("stream '%s' is linked to %s",
							pw_properties_get(
								pw_impl_node_get_properties(st->node),
								PW_KEY_NODE_NAME) ?: "?",
							o->mixer_name);
					stream_apply(st);

					duck_publish(o);
				}
				break;
			}
			break;
		}
		return;
	}

	if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
		return;

	node = (struct pw_impl_node *) pw_global_get_object(global);
	if (node == NULL)
		return;

	p = pw_impl_node_get_properties(node);
	if (p == NULL)
		return;

	klass = pw_properties_get(p, PW_KEY_MEDIA_CLASS);

	/* Playback streams: this is where "absolute" and "running" are
	 * learned. Tracked for every stream rather than only the absolute
	 * ones, because a stream acquires the property after it is created
	 * and the release has to be seen on a stream that was absolute and
	 * no longer is. */
	if (klass != NULL && strcmp(klass, "Stream/Output/Audio") == 0) {
		stream_add(impl, node);
		return;
	}

	if (klass == NULL || strcmp(klass, "Audio/Sink") != 0)
		return;

	/* Not our own mixer. It has no amplifier and no codec, so a curve on
	 * it would be a curve belonging to no hardware -- and it is the one
	 * sink that is never the default, so nothing would ever read it. */
	if (impl->out == NULL ||
	    spa_streq(pw_properties_get(p, PW_KEY_NODE_NAME) ?: "",
		      impl->out->sink.mixer_name))
		return;

	apply_tuning(impl->out, tuning_for(impl->out));
	publish_tuning_on(impl->out, node);
	publish_target_on(impl, node);
}

/* The card's own sink went away and the card is going with it, so the mixer
 * in front of it has nothing left to write to, nothing to duck and no level
 * to remember. A sink recreated for a port or profile change on a card that
 * still exists keeps the mixer, because the streams, the absolute window and
 * the duck all live on it and must survive the relay moving underneath. */
static void retire_mixer(struct output *o)
{
	struct pw_impl_node *node = o->sink.mixer;

	if (node == NULL)
		return;

	pw_log_info("the sink for %s is gone; retiring its mixer", o->mixer_name);

	/* Cleared before the destroy, not after: destroying the mixer removes
	 * its global, that removal comes back through on_global_removed on this
	 * very stack frame, and if the pointer is still set the re-entrant call
	 * destroys the same node a second time, which is a double free of the
	 * node's properties and an abort. */
	o->sink.mixer = NULL;
	o->sink.bound_id = 0;
	o->sink.hold = false;

	pw_impl_node_destroy(node);
}

static void on_global_removed(void *data, struct pw_global *global)
{
	struct impl *impl = data;
	struct pw_impl_node *node;
	const struct pw_properties *p;
	const char *klass, *dev, *name;
	struct output *o;

	if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
		return;

	/* The identity comes from the global, not from the object.
	 * pw_global_destroy() destroys the global's resources and only then
	 * unregisters it, and for a node the resource teardown is what frees the
	 * node -- so by the time this callback runs the object can be a pointer
	 * to a freed block. The global's own properties live until the global is
	 * freed, after this callback, and the object is only ever compared here,
	 * never dereferenced: comparing a stale pointer is meaningless at worst,
	 * reading through it is the use-after-free. A freed address could in
	 * principle be reused for another node before this runs and match the
	 * wrong output; it does not happen, because the callback is inside the
	 * same global destruction and nothing has taken that block yet, and the
	 * action -- drop the pointer to the node that was here -- is the right
	 * one whatever now occupies the address. */
	node = pw_global_get_object(global);
	p = pw_global_get_properties(global);
	if (p == NULL)
		return;

	klass = pw_properties_get(p, PW_KEY_MEDIA_CLASS);
	if (klass == NULL || strcmp(klass, "Audio/Sink") != 0)
		return;

	/* Our own mixer is an Audio/Sink too, and it carries a device.id as
	 * well -- the policy has to find it by card -- so what tells the two
	 * apart is the name we gave it, not the presence of a device. */
	dev = pw_properties_get(p, PW_KEY_DEVICE_ID);
	if (dev == NULL)
		return;

	name = pw_properties_get(p, PW_KEY_NODE_NAME) ?: "?";

	spa_list_for_each(o, &impl->outputs, link) {
		struct pw_global *g;
		char id[32];

		/* Our own mixer, destroyed by someone else: pw-cli can destroy a
		 * node, and the core destroys every node before it destroys this
		 * module. The pointer has to go with the node, because everything
		 * that reads it afterwards assumes a live node -- retire_mixer()
		 * and output_free() would destroy a freed one, and
		 * ensure_mixer_node() would believe a mixer exists and never build
		 * the next one when the sink comes back. */
		if (node != NULL && node == o->sink.mixer) {
			if (o->sink.mixer != NULL) {
				pw_log_info("mixer for %s was destroyed", o->mixer_name);
				o->sink.mixer = NULL;
				o->sink.bound_id = 0;
				o->sink.hold = false;
			}
			continue;
		}

		if (o->sink.mixer == NULL || o->card_dev == NULL)
			continue;
		g = pw_impl_device_get_global(o->card_dev);
		if (g == NULL)
			continue;
		snprintf(id, sizeof(id), "%u", pw_global_get_id(g));
		if (strcmp(id, dev) != 0)
			continue;

		pw_log_info("sink '%s' for %s went away", name, o->mixer_name);
		/* A sink removed for a port or profile change leaves the card
		 * behind; the mixer stays and the policy will move the relay to
		 * the replacement sink. Only a card that is going away retires
		 * the mixer. */
		if (o->card_dev != NULL)
			return;
		retire_mixer(o);
		return;
	}
}

/* The context disconnects every core before it destroys the modules, so a
 * self connection still held when the module's own destroy runs is a pointer
 * to a freed core, and pw_core_disconnect() on it reads the block it has just
 * released. This is the moment the core is certainly still alive, and the
 * proxies that live on it -- the registry on the core, the metadata on the
 * registry -- are still destroyable here. */
static void on_context_destroy(void *data)
{
	struct impl *impl = data;

	/* Once the connection is gone so is everything under it, hooks
	 * included, and a hook whose proxy has been freed must not be touched:
	 * spa_hook_remove() writes to the list head inside the proxy. The
	 * pointer is what says whether the ground under those hooks is still
	 * there, so it is also what makes this safe to call twice -- the
	 * module's own destroy runs it again on a shutdown, where the context
	 * event has already been through. */
	if (impl->self_core == NULL)
		return;

	spa_hook_remove(&impl->app_md_hook);
	spa_hook_remove(&impl->self_registry_hook);
	if (impl->app_md != NULL) {
		pw_proxy_destroy((struct pw_proxy *) impl->app_md);
		impl->app_md = NULL;
	}
	if (impl->self_registry != NULL) {
		pw_proxy_destroy((struct pw_proxy *) impl->self_registry);
		impl->self_registry = NULL;
	}
	if (impl->self_core != NULL) {
		pw_core_disconnect(impl->self_core);
		impl->self_core = NULL;
	}
}

static const struct pw_context_events context_events = {
	PW_VERSION_CONTEXT_EVENTS,
	.global_added = on_global_added,
	.global_removed = on_global_removed,
	.destroy = on_context_destroy,
};

/* ---- absolute streams ----
 *
 * What we know about each stream, and the only place the words "absolute"
 * and "running" are ever compared. The mixer never sees this list: it reads
 * one published word and one refcounted per-port bit, which is everything it
 * needs and nothing it can get stale on.
 */

/* Recompute the one bit the mixer acts on and publish it with the duck.
 *
 * Both go in one store: an absolute stream starting changes both, and a
 * mixer that saw abs_active with a stale duck would arm the codec against a
 * level that had not landed. A slider move during absolute playback changes
 * the duck with the bit steady, and the mixer applies it and arms nothing. */
/* Tell the ALSA device to stop reporting hardware volume changes.
 *
 * During an absolute window the codec is pinned at the ceiling, and an
 * element change event from that write would be read by WirePlumber as a
 * user setting the volume to maximum, which is how the applet used to
 * snap to full scale on every notification. The gate is the device's own
 * filter, in the ACP element callback, and it belongs to whoever raises
 * the hardware: this module knows the window and it knows the device,
 * which is the announced output and never any of the others.
 *
 * It used to be a WirePlumber script, and the cost of it not knowing which
 * device mattered was a Props write to every audio device on every edge,
 * measured at over a thousand transitions in twelve seconds of clicking.
 */
void hw_gate(struct output *out, bool on)
{
	struct impl *impl = out->impl;
	uint8_t buf[128];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_pod_frame f[2];
	const struct spa_pod *param;

	if (!dev_usable(out))
		return;

	spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_prop(&b, SPA_PROP_params, 0);
	spa_pod_builder_push_struct(&b, &f[1]);
	spa_pod_builder_string(&b, "maemo.hw-volume-gate");
	spa_pod_builder_bool(&b, on);
	spa_pod_builder_pop(&b, &f[1]);
	param = spa_pod_builder_pop(&b, &f[0]);

	if (pw_impl_device_set_param(out->route.dev, SPA_PARAM_Props, 0, param) < 0)
		pw_log_warn("hardware volume gate %s not accepted", on ? "up" : "down");
	else if (impl->debug)
		pw_log_info("hardware volume gate %s", on ? "up" : "down");
}

static void duck_publish(struct output *out)
{
	struct impl *impl = out->impl;
	bool active = false;
	bool was_active = out->boost.active;
	struct stream *st;

	retry_peers(out);
	{
		unsigned n = 0, any = 0;
		spa_list_for_each(st, &impl->streams, link) {
			/* Streams are tracked module-wide and owned by the output
			 * their link landed on; a stream that has not linked yet
			 * belongs to nobody and is counted by nobody. */
			if (st->out != out)
				continue;
			if (st->running)
				any++;
			if (st->absolute && st->running) {
				active = true;
				n++;
			}
		}
		out->n_running = any;
		/* An absolute stretch has begun: however it ends, in a stream
		 * going idle or in the client destroying it, the codec is owed
		 * its way back and the graph owes the mixer a cycle to arm it
		 * in. Cleared when the release is queued. */
		if (active)
			vol_storeb(&out->sink.owe_release, true);
		hold_update(out);
	}

	/* The duck is the ladder's amplitude for the current rung, not a
	 * readback of the control.
	 *
	 * A readback looks more honest -- "duck by what the hardware is
	 * actually doing rather than what we asked for" -- and on this rig it
	 * agreed with the ladder to within a thousandth, so it bought nothing.
	 * What it did cost was severe: with overlapping absolute streams the
	 * control is already at MAX when the second stream starts, so the
	 * readback returns MAX, and that value is both the duck and the
	 * release target. The release then "restores" unity and the codec
	 * sticks at full volume with nothing pending. Measured, not
	 * theorised: five pooled clicks left the codec at 1.0000.
	 *
	 * The ladder tracks the slider, which is the only thing that may
	 * legitimately move the codec while no absolute stream is playing. */
	/* Opening: start fresh on slider moves. Only here -- see codec_request
	 * for why a readback taken on a later overlapping stream is poison. */
	if (active && !was_active) {
		/* The gate says "this output's codec is the module's to write",
		 * so it only goes up where we can aim at an element: with a
		 * control and a sink that advertises a synchronisable stage.
		 * An output without an element is treated like a Bluetooth one
		 * -- the route is its channel, unaimed writes included, and it
		 * must not be gated. Nothing in a window touches mute. */
		if (out->codec.ctl.ok && vol_loadb(&out->sink.sync))
			hw_gate(out, true);
		/* Nothing is remembered, so the release restores the amplitude
		 * the ladder is holding, which is the only thing that may
		 * legitimately move the codec while no absolute stream plays. A
		 * readback used to be taken here off the route, but a route
		 * carries a volume only when the port declares a control for it
		 * and no port does now, so it answered unknown on every card and
		 * the release has been taking the ladder's value all along. */
		vol_storef(&out->boost.restore, -1.0f);
		vol_storeb(&out->boost.slider_during, false);
		/* On a substituted port the step read at the bind is the only
		 * record of what to put back, so the opening edge leaves it
		 * alone; on the ordinary path the remembered level is the
		 * amplitude above and this step belongs to nothing. */
		if (!vol_loadb(&out->boost.sub))
			out->boost.restore_step = -1;
	}
	if (!active && was_active) {
		/* Lifted on the edge, not after the restore write lands: the
		 * release is meant to be announced, that is the level the user
		 * is left at, and the script that used to do this said so. */
		hw_gate(out, false);
	}
	if (!active) {
		vol_storef(&out->boost.restore, -1.0f);
		vol_storeb(&out->boost.slider_during, false);
		if (!vol_loadb(&out->boost.sub))
			out->boost.restore_step = -1;
		/* A reassert that was set while the window was open is left
		 * pending, not drained. It was set for a device change, and a
		 * device change blinks the window shut for a moment as the sink
		 * is rebuilt; draining here throws the re-statement away
		 * precisely when it was meant for. Left pending it is honoured
		 * on the first cycle after the window is back, and the mixer
		 * only honours it while the word still says absolute is live,
		 * so a leftover one cannot raise the codec into a closed
		 * window. */
	}

	/* The invariant is `duck x MAX == slider level`, and MAX is the top
	 * rung of the ladder rather than unity, so the duck is the rung
	 * divided by that ceiling. With the ladder's top at -9 dB this is a
	 * third less attenuation than before, and the notification lands at
	 * the loudest the slider can produce instead of above it. */
	vol_storeb(&out->boost.active, active);
	apply_silence(out);
	{
		float duck;
		if (vol_loadb(&out->boost.sub))
			/* Resolved at bind from the two steps; -1 means the
			 * stage could not be read, and guessing a ratio is
			 * worse than not ducking at all. */
			duck = out->boost.duck >= 0.0f ? out->boost.duck : 1.0f;
		else
			duck = maemo_vol_map_is_silence(out->map,
					impl->slider_step) ?
				0.0f : out->codec.amp / out->boost.max;
		if (duck > 1.0f)
			duck = 1.0f;
		/* Published even while nothing absolute plays: the mixer arms a
		 * raise from absolute samples in a cycle the word may not have
		 * caught up with yet, and ducks that cycle from this value. */
		maemo_vol_state_publish(&out->vstate, duck, active);
		pw_log_info("absolute volume %s (duck %.4f = %.4f / %.4f)",
				active ? "ON" : "off", (double) duck,
				(double) out->codec.amp, (double) out->boost.max);
	}

	/* Arm the codec here, on the stream's own state change.
	 *
	 * This used to be the mixer's decision, reached through an edge it
	 * noticed while processing. That had two failure modes and both were
	 * silent: an absolute stream can stop while the graph is idle, in
	 * which case nobody processes, nobody sees the edge and the codec
	 * stays at MAX; and with the edge consumed by whichever instance
	 * won the compare-exchange, a losing arming path lost the transition
	 * outright with nothing to retry it.
	 *
	 * The module already watches every stream's node state, so the
	 * transition is observed unconditionally. The mixer still owns the
	 * timing -- it publishes the graph's delay and rate -- so the
	 * deadline is still computed from the same clock as before, just
	 * from the side that cannot miss the event. */
	if (active != was_active) {
		/* Whether a change is due is decided here, on the stream's own
		 * state, because this is the one place that is guaranteed to
		 * see the transition. *When* it must become audible is not:
		 * that belongs to the cycle whose samples the duck lands on,
		 * which only the mixer can name. So the decision is published
		 * in the word above, the graph is held up so the mixer is
		 * certainly running to notice it, and the mixer comes back
		 * with an absolute deadline. */
		mixer_hold_property(out, true);
	}
}

/* State this stream's absolute bit on every mix port of its output that
 * belongs to it.
 *
 * Called whenever either half changes, the bit or the set of ports, so the
 * order of arrival does not matter and the last writer states the truth. */


/* Which stream does this peer id belong to, asked when it is needed rather
 * than remembered in advance.
 *
 * The mixer hands us the peer id of the port that landed on it, and that id
 * is the global id of a port of the stream, so the answer is in the object
 * graph already, global -> port -> node -> the stream tracking that node.
 * Nothing has to arrive before anything else, nothing has to be sized, and
 * nothing can go stale, because the question is asked of the live graph each
 * time.
 */
static struct stream *stream_for_peer(struct impl *impl, uint32_t peer_id)
{
	struct pw_global *g = pw_context_find_global(impl->ctx, peer_id);
	struct pw_impl_port *port;
	struct pw_impl_node *node;
	struct stream *st;

	if (g == NULL || !pw_global_is_type(g, PW_TYPE_INTERFACE_Port))
		return NULL;
	port = pw_global_get_object(g);
	if (port == NULL)
		return NULL;
	node = pw_impl_port_get_node(port);
	if (node == NULL)
		return NULL;

	spa_list_for_each(st, &impl->streams, link)
		if (st->node == node)
			return st;
	return NULL;
}

/* State a port's kind on it, and the peer claim with it. A port is marked
 * once the graph can say whose it is, which is not necessarily when it is
 * named -- see retry_peers(). */
static void mark_peer(struct output *out, uint32_t pid,
		struct maemo_port_data *data, struct stream *st)
{
	if (st->absolute)
		maemo_vol_state_abs_peer_add(&out->vstate, pid);
	else
		maemo_vol_state_abs_peer_remove(&out->vstate, pid);

	maemo_port_data_set(data, MAEMO_PORT_STREAM, true);
	maemo_port_data_set(data, MAEMO_PORT_ABSOLUTE, st->absolute);
	pw_log_debug("join: peer %u of '%s' marked%s", pid,
			pw_properties_get(pw_impl_node_get_properties(st->node),
					  PW_KEY_NODE_NAME) ?: "?",
			st->absolute ? " ABSOLUTE" : " duckable");
}

/* Whose port is this? Claim the stream to this output and state it on the
 * port. One answer for every place that asks: the mixer naming a port, and
 * the retry below. */
static bool resolve_peer(struct output *out, uint32_t pid,
		struct maemo_port_data *data)
{
	struct stream *st = stream_for_peer(out->impl, pid);

	if (st == NULL)
		return false;

	if (st->out != out) {
		st->out = out;
		pw_log_info("stream '%s' is linked to %s",
				pw_properties_get(pw_impl_node_get_properties(st->node),
						  PW_KEY_NODE_NAME) ?: "?",
				out->mixer_name);
	}
	mark_peer(out, pid, data, st);
	return true;
}

/* Ask again, for every port of this output the graph could not place when it
 * was named.
 *
 * The mixer names a peer as soon as the port is made, and a moved stream's
 * port is named again on the mixer it moved to. That can come before the
 * port is attached to its node, in which case the lookup answers nothing and
 * the port is left unmarked -- and an unmarked port carries unity, which is
 * a stream that is not ducked: the music jumps with every click while the
 * window itself is in order, and only a new stream (a fresh port) heals it.
 * Asking here rather than only on the events that name ports means the
 * answer arrives on the next event of any kind, before the next click.
 */
static void retry_peers(struct output *out)
{
	unsigned int j;

	for (j = 0; j < out->n_peers; j++) {
		struct maemo_port_data *data = out->peers[j].data;

		if (!maemo_port_data_test(data, MAEMO_PORT_STREAM))
			resolve_peer(out, out->peers[j].peer_id, data);
	}
}

static void stream_apply(struct stream *st)
{
	struct output *out = st->out;
	unsigned int j;

	/* No output means the stream has not been linked to anybody's mixer
	 * yet: there is no port to mark and no absolute claim to make. */
	if (out == NULL)
		return;

	/* What kind of stream this is comes from the node's own property and is
	 * true from the moment the node exists, so read it here rather than
	 * carry what the last info change happened to see. With a cached stream
	 * the info change arrives at activation, which is after the graph
	 * already holds the first samples, and a mark that lands after the data
	 * it describes makes the raise follow the sound instead of leading it. */
	{
		const struct pw_properties *p = pw_impl_node_get_properties(st->node);
		const char *a = pw_properties_get(p, "x-maemo.volume.absolute");
		st->absolute = a != NULL && strcmp(a, "1") == 0;
	}

	/* Walk this output's mix ports and ask each one whose it is. Every port
	 * of the stream is covered because every port that linked here appears
	 * here, and a stereo pair cannot end up with one channel absolute and
	 * the other ducked. */
	for (j = 0; j < out->n_peers; j++)
		if (stream_for_peer(st->impl, out->peers[j].peer_id) == st)
			mark_peer(out, out->peers[j].peer_id, out->peers[j].data, st);
}

/* The mixer named a mix port by peer id. Keep our own reference to it; the
 * mixer holds its own and drops it when the port goes. */
/* The mixer named a mix port by peer id. Keep our own reference to it; the
 * mixer holds its own and drops it when the port goes. */
static void peer_add(struct output *out, uint32_t peer_id,
		struct maemo_port_data *data)
{
	unsigned int i;

	/* The same port of the same mixer instance announcing itself again is
	 * the same fact twice, and holding it twice fills the table with copies
	 * until a genuinely new stream is refused and never recognised as
	 * absolute. Distinct objects for one peer id stay distinct entries --
	 * see peer_drop(), which is why this cannot simply key on peer id. */
	for (i = 0; i < out->n_peers; i++) {
		if (out->peers[i].peer_id == peer_id && out->peers[i].data == data)
			return;
	}

	if (out->n_peers >= PEERS) {
		pw_log_warn("peer table full (%u); a stream will not be "
				"recognised as absolute", out->n_peers);
		return;
	}
	out->peers[out->n_peers].peer_id = peer_id;
	out->peers[out->n_peers].data = maemo_port_data_ref(data);
	out->n_peers++;
}

/* Remove every object published for this peer id.
 *
 * There is usually more than one: the core instantiates the mixer factory
 * more than once, and each instance gets its own port and therefore its own
 * port data for the same peer. Deduplicating by peer id -- which is what an
 * earlier version did -- keeps the first object and marks that one, while a
 * different instance is the one that actually mixes. The symptom was a click
 * ducked to the rung even though the codec had gone to MAX: the flag was set,
 * just on an object nobody was reading. */
static void peer_drop(struct output *out, uint32_t peer_id)
{
	unsigned int i;

	for (i = 0; i < out->n_peers; ) {
		if (out->peers[i].peer_id != peer_id) {
			i++;
			continue;
		}
		maemo_port_data_set(out->peers[i].data, MAEMO_PORT_ABSOLUTE, false);
		maemo_port_data_unref(out->peers[i].data);
		out->peers[i] = out->peers[out->n_peers - 1];
		out->n_peers--;
	}
}


static void stream_info_changed(void *data, const struct pw_node_info *info)
{
	struct stream *st = data;
	const struct pw_properties *p = pw_impl_node_get_properties(st->node);
	const struct pw_node_info *now;
	const char *a;
	bool running;

	a = pw_properties_get(p, "x-maemo.volume.absolute");
	st->absolute = a != NULL && strcmp(a, "1") == 0;

	now = pw_impl_node_get_info(st->node);
	running = now != NULL && now->state == PW_NODE_STATE_RUNNING;
	if (running != st->running) {
		st->running = running;
		pw_log_info("stream %s %s",
				pw_properties_get(p, PW_KEY_NODE_NAME) ?: "?",
				running ? "running" : "idle");
	}

	stream_apply(st);
	if (st->out != NULL)
		duck_publish(st->out);
}

static void stream_destroy(void *data)
{
	struct stream *st = data;

	spa_hook_remove(&st->listener);

	/* The claim is keyed by peer id and PipeWire recycles ids, so a claim
	 * left behind is handed to whichever stream is born with that id next.
	 * The ports are still present at this moment, which is what lets the
	 * lookup answer. */
	if (st->out != NULL) {
		struct output *o = st->out;
		unsigned int j;

		for (j = 0; j < o->n_peers; j++)
			if (stream_for_peer(st->impl, o->peers[j].peer_id) == st)
				maemo_vol_state_abs_peer_remove(&o->vstate,
						o->peers[j].peer_id);
	}

	spa_list_remove(&st->link);

	/* The word that says an absolute stream is playing is computed from the
	 * list this stream is on, and a client that destroys the stream after its
	 * last write sends no info change to recompute it. A word left true is a
	 * codec the mixer is still waiting to hand back, and it waits forever.
	 * The release is an edge, so it has to be produced here if nowhere else
	 * will. A stream that never got a link belongs to no output and has
	 * never been counted by one, so there is nothing to release. */
	if (st->out != NULL)
		duck_publish(st->out);
	free(st);
}

static const struct pw_impl_node_events stream_events = {
	PW_VERSION_IMPL_NODE_EVENTS,
	.info_changed = stream_info_changed,
	.destroy = stream_destroy,
};

static void stream_add(struct impl *impl, struct pw_impl_node *node)
{
	struct stream *st = calloc(1, sizeof(*st));

	if (st == NULL)
		return;
	st->impl = impl;
	st->node = node;
	st->out = NULL;
	spa_list_append(&impl->streams, &st->link);
	pw_impl_node_add_listener(node, &st->listener, &stream_events, st);
	/* The mixer may have published this stream's ports before the stream
	 * was tracked, in which case nothing has yet stated this stream's
	 * absolute bit on them; the claim is a lookup, so restating it here
	 * costs nothing and covers the order of arrival either way. */
	stream_apply(st);
	stream_info_changed(st, NULL);
}


/* The mixer tells us a mix port learned its peer.
 *
 * This runs on the main loop: the core reaches port_set_mix_info through
 * port negotiation (do_negotiate -> pw_impl_port_set_param -> setup_mixer),
 * not from the data loop. That was assumed the other way round first and the
 * assumption showed up as a crash in a re-entrant invoke onto the loop we
 * were already on, so it is stated here rather than inferred.
 *
 * Being on our own loop is what makes holding a reference safe: nothing can
 * be freed underneath us mid-callback.
 */
/* Ownership from the link, which is the rule, rather than from a property,
 * which is a courtesy.
 *
 * A stream belongs to the output whose mixer it is linked to. The mixer is
 * the one that knows, it publishes the peer id of the port that landed on
 * it, and that peer id is one we recorded from the stream's Port globals
 * long before anything linked. A stream the policy aimed at the mixer
 * carries no target property at all -- the policy writes metadata, not the
 * node's properties -- so a lookup by target answers nothing for exactly
 * the streams the policy routed, which is most of them.
 */


static void port_published(void *user_data, uint32_t peer_id,
		struct maemo_port_data *data)
{
	struct output *out = user_data;
	struct impl *impl = out->impl;
	struct stream *st;

	/* The mixer named a port: whoever owns it is now this output's, and
	 * the answer comes from the graph rather than from anything remembered. */
	st = stream_for_peer(impl, peer_id);

	if (data == NULL) {
		/* The mix port went away. The stream may still exist -- a
		 * cached SAMPLE_PLAY stream is paused, not destroyed -- so
		 * this is not the stream's end and must not be treated as
		 * one; only the association is dropped, and only if nothing
		 * else of that stream still links here. */
		unsigned int j;
		bool still = false;

		peer_drop(out, peer_id);
		if (st != NULL && st->out == out) {
			for (j = 0; j < out->n_peers; j++)
				if (stream_for_peer(impl, out->peers[j].peer_id) == st)
					still = true;
			if (!still)
				st->out = NULL;
		}
		duck_publish(out);
		return;
	}

	peer_add(out, peer_id, data);
	if (!resolve_peer(out, peer_id, data)) {
		struct pw_global *g = pw_context_find_global(impl->ctx, peer_id);
		pw_log_debug("%s: port of peer %u does not resolve to a stream yet "
				"(global %p, type %s, object %p)",
				out->mixer_name, peer_id, (void *) g,
				g ? pw_global_get_type(g) : "?",
				g ? pw_global_get_object(g) : NULL);
	}

	/* Ownership can turn "nothing absolute on this output" into "something
	 * absolute on this output" without any other event arriving. */
	duck_publish(out);

	/* A stream that comes back after a route switch gets the absolute level
	 * re-stated on the new control, from the mixer's next cycle. */
	if (vol_loadb(&out->boost.active))
		maemo_vol_state_reassert(&out->vstate);
}

/* ---- module lifetime ---- */

static void on_module_destroy(void *data)
{
	struct impl *impl = data;
	struct output *o, *on;
	struct stream *st, *stn;

	/* The sink node owns this list, not us: if we are torn down with the
	 * hook still linked, the next emit on that node calls through freed
	 * memory in the impl we are about to free. Three different crash
	 * signatures in three minutes, all of them hook lists. */
	spa_hook_remove(&impl->ctx_hook);
	spa_hook_remove(&impl->mod_hook);

	/* Under a shutdown this has already happened, from the context's own
	 * destroy event while the core was alive. Under a module unload the
	 * context survives, so the same teardown runs here. */
	on_context_destroy(impl);

	spa_hook_remove(&impl->md_hook);

	/* The codec thread writes through the snd_ctl handle and posts back
	 * to the main loop, so it has to be stopped before either is gone.
	 * The poll is blocking, hence the wake before the join. */
	/* Every output, not just the announced one: each carries a thread, a
	 * loop, a timer, an ALSA handle and hooks of its own, and impl is
	 * freed below while they could still be running.
	 *
	 * Stopped and freed. Freeing the shell rather than leaking it is only
	 * possible because on_global_removed() clears sink.mixer when the mixer
	 * node goes away: the core destroys every node before it destroys this
	 * module, so an output that still held its mixer here would be holding a
	 * freed node and output_free() -> retire_mixer() would destroy it a
	 * second time, which is what used to die in remove_segment_owner. The
	 * dangling pointer was the whole problem; with it cleared nothing in the
	 * shell points at a dead object, and the shells go with the impl instead
	 * of one leaking per card.
	 *
	 * This also decides what the unload hazard is: the native protocol has no
	 * unload op, so a module loaded from the config is never destroyed by a
	 * client (pw-cli's unload-module only destroys a module its own session
	 * loaded), and this function therefore runs from the context's teardown,
	 * where every node is already gone and nothing can invoke into the codec
	 * loop any more. That is also why unload-then-reload is not a supported
	 * operation to begin with: the mixer nodes keep their names, and a
	 * restart of the daemon is what a config change needs.
	 */
	spa_list_for_each_safe(o, on, &impl->outputs, link) {
		/* The port watches go first: the mixer's input ports carry watches
		 * that reach back into this output, and a port configured after the
		 * module is gone would hand the mixer a freed state and refresh
		 * latency through a freed context. output_free() stops the output
		 * itself -- thread, loop, timer, ALSA handle, device hooks -- and
		 * unlinks the shell; calling output_stop() here as well would run
		 * spa_hook_remove() over the device hooks twice, which is not
		 * idempotent and only survives because nothing touches the lists
		 * in between. */
		maemo_route_port_watches_clear(o);
		mixer_hold_property(o, false);
		output_free(o);
	}

	spa_list_for_each_safe(st, stn, &impl->streams, link) {
		spa_hook_remove(&st->listener);
		spa_list_remove(&st->link);
		free(st);
	}

	free(impl->app_target);
	free(impl->default_tuning);
	free(impl->default_tuning_incall);
	free(impl);
}

static const struct pw_impl_module_events mod_events = {
	PW_VERSION_IMPL_MODULE_EVENTS,
	.destroy = on_module_destroy,
};

/* pipewire hands module args over as a single string with the config's
 * spacing intact, so `key = value` arrives with the '=' detached from
 * its key. Collapse the whitespace around each '=' so the rest can split
 * on whitespace and still find the pair.
 *
 * The comments come along too, because the string is the config text and
 * not a parsed dictionary: a drop-in with a dozen explanatory lines
 * produced a hundred "malformed arg" warnings per start, one per word of
 * prose, which buried anything worth reading. So a '#' outside a quoted
 * value drops everything up to the end of that line, which is what a
 * comment means in this format. */
static char *normalize_args(const char *args)
{
	size_t n = strlen(args);
	char *out = malloc(n + 1);
	size_t o = 0;
	const char *p = args;
	bool in_q = false;

	if (out == NULL)
		return NULL;

	while (*p) {
		if (*p == '"')
			in_q = !in_q;

		if (*p == '#' && !in_q) {
			while (*p != '\0' && *p != '\n')
				p++;
			continue;
		}

		if (*p == '=') {
			while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\t' ||
					 out[o - 1] == '\n' || out[o - 1] == '\r'))
				o--;
			out[o++] = '=';
			p++;
			while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
				p++;
		} else {
			out[o++] = *p++;
		}
	}
	out[o] = '\0';
	return out;
}

/* Trim surrounding whitespace and a matching pair of quotes, in place.
 *
 * The caller keeps ownership of the buffer, so this must hand back exactly
 * the pointer it was given. An earlier version advanced past a leading
 * quote and returned that, so the free() at module teardown was handed a
 * pointer one byte into the allocation and aborted with
 * "free(): invalid pointer". It only ever fired on shutdown, which is how
 * it survived every functional test run against it. */
static char *strip_quotes(char *s)
{
	char *base = s;
	size_t n;

	if (s == NULL)
		return NULL;

	while (*s == ' ' || *s == '\t')
		s++;
	n = strlen(s);
	while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
		s[--n] = '\0';

	if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"') ||
		       (s[0] == '\'' && s[n - 1] == '\''))) {
		s[n - 1] = '\0';
		memmove(base, s + 1, n - 1);
	}
	return base;
}

int pipewire__module_init(struct pw_impl_module *module, const char *args)
{
	struct pw_context *ctx = pw_impl_module_get_context(module);
	struct impl *impl;
	struct pw_impl_metadata *md;
	const char *md_name = ROUTE_NS;
	char vsink_name[128] = "maemo_mixer";
	struct pw_properties *cfg;

	impl = calloc(1, sizeof(*impl));
	if (impl == NULL)
		return -ENOMEM;

	impl->ctx = ctx;
	impl->debug = true;
	impl->slider_step = -1;

	spa_list_init(&impl->outputs);
	spa_list_init(&impl->streams);

	cfg = pw_properties_new(NULL, NULL);
	if (cfg == NULL) {
		/* Every setting below reads through it, and the getters
		 * dereference the dict without checking, so there is no
		 * degraded way to carry on: a module that cannot have its
		 * settings has no business starting. */
		pw_log_error("no memory for the module's own settings");
		free(impl);
		return -ENOMEM;
	}
	if (args != NULL && *args != '\0') {
		char *dup = normalize_args(args);
		char *tok, *p = dup;
		while (p != NULL && (tok = strsep(&p, " \t\n\r")) != NULL) {
			char *eq;
			if (*tok == '\0' || !strcmp(tok, "{") || !strcmp(tok, "}"))
				continue;
			eq = strchr(tok, '=');
			if (eq == NULL) {
				pw_log_warn("ignoring malformed arg '%s'", tok);
				continue;
			}
			*eq = '\0';
			pw_properties_set(cfg, tok, eq + 1);
		}
		free(dup);
	}

	impl->debug = pw_properties_get_int32(cfg, "debug", 1) != 0;
	impl->default_channels = (uint32_t) pw_properties_get_int32(cfg,
			"route.channels", 2);
	/* On unless turned off: this is what persists the user's level
	 * against the device so the handset restores where it was left. */
	impl->save_requested = pw_properties_get_bool(cfg, "save", true);
	impl->vsink_enable = pw_properties_get_bool(cfg, "vsink.enable", 0);
	/* Copied, not borrowed: cfg is gone by the time the sink is built,
	 * and a pointer into its dict would outlive it. */
	{
		const char *n = pw_properties_get(cfg, "vsink.name");
		if (n != NULL)
			snprintf(vsink_name, sizeof(vsink_name), "%s", n);
		snprintf(impl->vsink_prefix, sizeof(impl->vsink_prefix), "%s", vsink_name);
	}

	/* The fallback ladder is required configuration, not a nicety.
	 * Without it a node that no rule gave a curve to has no ladder,
	 * and the slider would have nothing to quantise against. Refuse to
	 * load instead: a module running with no ladder looks alive while
	 * the volume is wrong, which is worse than absent.
	 *
	 * Duplicated, not borrowed: cfg is freed once init finishes and
	 * this is read again on every later ladder resolution. */
	{
		const char *dt = pw_properties_get(cfg, DEFAULT_TUNING_KEY);
		const char *dti = pw_properties_get(cfg, DEFAULT_TUNING_INCALL_KEY);

		if (dt == NULL || *dt == '\0') {
			pw_log_error("missing required '%s' in module args; "
				     "refusing to load", DEFAULT_TUNING_KEY);
			pw_properties_free(cfg);
			free(impl);
			return -EINVAL;
		}
		impl->default_tuning = strip_quotes(strdup(dt));
		/* Optional: a device without a call ladder falls back to the
		 * ordinary one, which is what a sink with no telephony is. */
		if (dti != NULL && *dti != '\0')
			impl->default_tuning_incall = strip_quotes(strdup(dti));
	}


	pw_context_add_listener(ctx, &impl->ctx_hook, &context_events, impl);
	pw_impl_module_add_listener(module, &impl->mod_hook, &mod_events, impl);


	{
		/* From the parsed args, not from the module properties: this
		 * module reads its own args string, and pw_impl_module_get_-
		 * properties() does not carry them -- reading the wrong one
		 * silently produced no margin at all.
		 *
		 * Absent means no margin, which is the honest default for a
		 * pipeline whose published delay has been checked. */
		const char *v;
		if ((v = pw_properties_get(cfg, "maemo.raise-margin-usec")))
			impl->raise_margin_ns = strtoll(v, NULL, 10) * 1000;
		if ((v = pw_properties_get(cfg, "maemo.lower-margin-usec")))
			impl->lower_margin_ns = strtoll(v, NULL, 10) * 1000;
		impl->raise_margin_default = impl->raise_margin_ns;
		impl->lower_margin_default = impl->lower_margin_ns;
		pw_log_info("codec margins: raise %lld us, lower %lld us",
				(long long) (impl->raise_margin_ns / 1000),
				(long long) (impl->lower_margin_ns / 1000));

		/* There is no configured control to open. The route the policy
		 * announces names the control that carries its volume, and
		 * that is the only source: a board fact written into a config
		 * line is a second truth for the same thing, and the two of
		 * them were already disagreeing, the config naming a control
		 * the card does not have and the announcement arriving empty
		 * because the lookup was scoped to the card rather than the
		 * output. A route with no element, a Bluetooth sink among
		 * them, leaves the codec path off, which is the truth for
		 * that output. */
	}


	{
		struct pw_loop *ml = pw_context_get_main_loop(impl->ctx);
		/* Test instrumentation, separate channel: lets the bump/dip
		 * harness drive the same crossing without an absolute
		 * stream. Harmless when the environment variables are unset. */
		maemo_swstep_arm(ml->loop, swstep_request_cb, impl);
	}

	/* One output per card that exists. There may be none yet, the device
	 * monitor enumerates cards on its own schedule and this module does
	 * not have to be the last one loaded, so everything below and every
	 * per-output entry point has to live with impl->out being NULL until
	 * a card turns up. */
	outputs_sync(impl);


	/* The routing policy will not act until our namespace exists, so
	 * this is load-bearing rather than cosmetic. */
	md = pw_context_create_metadata(ctx, md_name,
			pw_properties_new(NULL, NULL), 0);
	if (md == NULL) {
		pw_log_error("could not create metadata '%s'; the routing "
				"policy will not route", md_name);
	} else {
		static const struct pw_impl_metadata_events md_events = {
			PW_VERSION_IMPL_METADATA_EVENTS,
			.property = on_route_property,
		};
		pw_impl_metadata_add_listener(md, &impl->md_hook,
				&md_events, impl);
		if (pw_impl_metadata_register(md, NULL) < 0)
			pw_log_error("could not register metadata '%s'", md_name);
	}

	connect_to_self(impl);

	pw_properties_free(cfg);
	return 0;
}

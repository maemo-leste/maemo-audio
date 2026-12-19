/* What gain a port gets, and what a port that is found late gets.
 *
 * SPDX-License-Identifier: MIT
 *
 * The duck is opt-in: a port is ducked only once the module has named it a
 * stream. That is what makes a re-linked port, named before the graph can say
 * whose it is, come out at unity and be heard as a stream that is not ducked
 * -- so the transition from "named but not found" to "found and duckable" is
 * the one worth pinning: it must duck as soon as the mark lands, and the
 * window must not have to be re-opened for it.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <spa/utils/defs.h>
#include <spa/utils/string.h>

#include "maemo-vol-state.h"

static struct maemo_vol_state state;
static int fails;

static void check(const char *what, float got, float want)
{
	if (got == want) {
		printf("  ok   %s\n", what);
		return;
	}
	printf("  FAIL %s: got %.4f want %.4f\n", what, (double) got, (double) want);
	fails++;
}

int main(void)
{
	struct maemo_port_data *port;
	uint64_t word;

	maemo_vol_state_init(&state);

	/* Nothing absolute: the codec carries the level, nothing is scaled. */
	maemo_vol_state_publish(&state, 0.5f, false);
	word = maemo_vol_state_load(&state);
	port = maemo_port_data_new(7);
	check("closed window, marked port stays unity",
			maemo_input_gain(SPA_ID_INVALID, port, word, false), 1.0f);

	/* Named but not found: the module has the peer, not the stream. */
	maemo_vol_state_publish(&state, 0.25f, true);
	word = maemo_vol_state_load(&state);
	check("open window, port named but unmarked is unity",
			maemo_input_gain(SPA_ID_INVALID, port, word, false), 1.0f);

	/* The graph answers later and the mark lands: from this word on the
	 * port is ducked, without any other event and without re-opening. */
	maemo_port_data_set(port, MAEMO_PORT_STREAM, true);
	check("open window, found port is ducked",
			maemo_input_gain(SPA_ID_INVALID, port, word, false), 0.25f);

	/* The absolute stream is unity: the hardware carries it. */
	maemo_port_data_set(port, MAEMO_PORT_ABSOLUTE, true);
	check("open window, absolute port is unity",
			maemo_input_gain(SPA_ID_INVALID, port, word, false), 1.0f);

	/* It can stop being absolute again -- a cached stream plays both ways. */
	maemo_port_data_set(port, MAEMO_PORT_ABSOLUTE, false);
	check("open window, port duckable again",
			maemo_input_gain(SPA_ID_INVALID, port, word, false), 0.25f);

	/* The sink side runs at unity, which is what makes it a passthrough. */
	check("open window, sink role is unity",
			maemo_input_gain(3, port, word, false), 1.0f);

	/* A port whose peer went away is unmarked, not ducked, until it is
	 * found again -- the same transition in reverse. */
	maemo_port_data_set(port, MAEMO_PORT_STREAM, false);
	check("open window, unnamed port is unity again",
			maemo_input_gain(SPA_ID_INVALID, port, word, false), 1.0f);

	/* A cycle that carries absolute samples is ducked from the value in
	 * the word even before the active bit has caught up: the mixer arms
	 * its raise from those samples, and a cycle left at unity there is
	 * the music heard at codec maximum until the word arrives. */
	maemo_port_data_set(port, MAEMO_PORT_STREAM, true);
	maemo_vol_state_publish(&state, 0.25f, false);
	word = maemo_vol_state_load(&state);
	check("inactive word, cycle carrying absolute samples is ducked",
			maemo_input_gain(SPA_ID_INVALID, port, word, true), 0.25f);
	check("inactive word, ordinary cycle stays unity",
			maemo_input_gain(SPA_ID_INVALID, port, word, false), 1.0f);

	/* No port at all is the same as unnamed. */
	check("open window, no port is unity",
			maemo_input_gain(SPA_ID_INVALID, NULL, word, false), 1.0f);

	/* The silence rung ducks to nothing rather than to the bottom rung. */
	maemo_port_data_set(port, MAEMO_PORT_STREAM, true);
	maemo_vol_state_publish(&state, 0.0f, true);
	word = maemo_vol_state_load(&state);
	check("silence rung ducks to zero",
			maemo_input_gain(SPA_ID_INVALID, port, word, false), 0.0f);

	maemo_port_data_unref(port);

	printf(fails ? "FAIL %d\n" : "ok %d\n", fails);
	return fails ? 1 : 0;
}

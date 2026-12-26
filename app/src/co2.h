/* wifi-ota-zephyr-display — CO2 relay client (milestone 6, iteration 2).
 *
 * Snapshot of the air-quality reading from the read-only CO2 relay on
 * the LAN (plain HTTP JSON, same contract as the sibling bench
 * ../embedded-with-agent/embedded-with-agent-test). Ported from that
 * project's battle-tested app/src/co2.c with this project's logging and
 * thread conventions; the module stores numbers and staleness flags
 * only — thresholds and presentation live with the UI.
 *
 * The combined /air endpoint serves everything in one request: ppm and
 * indoor_c for the chosen room, outdoor_c for the weather location.
 * This iteration displays only ppm+stale; the temperature fields are
 * parsed and stored anyway so the UI can grow into them without
 * touching the fetch path again. Missing fields stay INT32_MIN.
 */

#ifndef APP_CO2_H_
#define APP_CO2_H_

#include <stdbool.h>
#include <stdint.h>

struct app_co2_status {
	bool have_value; /* at least one good fetch ever succeeded */
	int ppm;	   /* last good CO2 value from the relay */
	bool stale;	   /* last fetch failed, or the relay flagged its
			    * cached value stale */
	int indoor_c;  /* probe temperature, tenths of a degree
			* (224 == 22.4 C); INT32_MIN = none */
	bool indoor_stale;
	int outdoor_c; /* outdoor temperature, tenths of a degree;
			* INT32_MIN = none */
	bool outdoor_stale;
};

/* Thread-safe snapshot of the latest reading. */
void co2_get_status(struct app_co2_status *out);

#endif /* APP_CO2_H_ */

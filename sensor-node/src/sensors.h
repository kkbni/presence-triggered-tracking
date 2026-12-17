#ifndef SENSORS_H
#define SENSORS_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/zbus/zbus.h>

// -------- SENSOR A: PIR --------

struct pir_msg {
	bool motion;
};

ZBUS_CHAN_DECLARE(pir_chan);

int pir_init(void);

// -------- SENSOR B: TOF --------

struct tof_msg {
	uint16_t mm;
	bool valid;         // false = nothing in range, mm is junk
	uint32_t period_ms; // sampling period this sample was taken with
};

ZBUS_CHAN_DECLARE(tof_chan);

#define TOF_PERIOD_MIN_MS 50
#define TOF_PERIOD_MAX_MS 60000
// the VL53L0X can't see further, anything above is junk
#define TOF_RANGE_MAX_MM 2000

int tof_init(void);
int tof_set_period(uint32_t period_ms);

#endif

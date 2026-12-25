/*
 * scroll-meter: persisted detent counter.
 *
 * Subscribes to ZMK's sensor_event so we don't have to fork &enc_scroll —
 * the keymap keeps using the standard sensor-rotate behavior, and we just
 * observe the rotation and bump a uint32_t once per scroll step.
 *
 * Persistence uses Zephyr's settings subsystem (NVS backend). Writes are
 * batched: every Nth increment + every reset hits flash. With N=25, even
 * a heavy 6,000-detent day is 240 writes, well under typical NVS wear.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <zmk/event_manager.h>
#include <zmk/events/sensor_event.h>
#include <zmk/sensors.h>

#include "scroll_counter.h"

LOG_MODULE_REGISTER(scroll_counter, CONFIG_ZMK_LOG_LEVEL);

#define SETTINGS_KEY "scroll_meter/count"

static atomic_t total = ATOMIC_INIT(0);
static atomic_t since_persist = ATOMIC_INIT(0);

static struct k_work persist_work;

uint32_t scroll_counter_get(void) {
    return (uint32_t)atomic_get(&total);
}

static void persist_now(struct k_work *w) {
    ARG_UNUSED(w);
    uint32_t v = (uint32_t)atomic_get(&total);
    int rc = settings_save_one(SETTINGS_KEY, &v, sizeof(v));
    if (rc) {
        LOG_WRN("settings_save_one(%s)=%d", SETTINGS_KEY, rc);
    } else {
        atomic_set(&since_persist, 0);
        LOG_DBG("persisted count=%u", v);
    }
}

void scroll_counter_add(uint32_t delta) {
    if (!delta) return;
    atomic_add(&total, (atomic_val_t)delta);
    atomic_val_t n = atomic_add(&since_persist, (atomic_val_t)delta) + (atomic_val_t)delta;
#if CONFIG_ZMK_SCROLL_COUNTER_PERSIST_EVERY > 0
    if (n >= CONFIG_ZMK_SCROLL_COUNTER_PERSIST_EVERY) {
        k_work_submit(&persist_work);
    }
#endif
}

void scroll_counter_reset(void) {
    atomic_set(&total, 0);
    atomic_set(&since_persist, 0);
    k_work_submit(&persist_work);
    LOG_INF("counter reset");
}

/* settings load callback */
static int counter_set(const char *name, size_t len, settings_read_cb read_cb,
                      void *cb_arg) {
    if (strcmp(name, "count") != 0) {
        return -ENOENT;
    }
    if (len != sizeof(uint32_t)) {
        return -EINVAL;
    }
    uint32_t v = 0;
    int rc = read_cb(cb_arg, &v, sizeof(v));
    if (rc < 0) return rc;
    atomic_set(&total, (atomic_val_t)v);
    LOG_INF("loaded count=%u", v);
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(scroll_meter, "scroll_meter", NULL,
                              counter_set, NULL, NULL);

/* sensor_event listener.
 *
 * ZMK raises a sensor_event for every edge of the A and B phases, not once
 * per scroll step. Accumulate the reported rotation and count a step each
 * time it crosses 360 / triggers-per-rotation degrees, the same rule
 * zmk,behavior-sensor-rotate uses to decide when to scroll. */
#define MICRODEGREES_PER_DEGREE 1000000

static int sensor_listener(const zmk_event_t *eh) {
    static int32_t remainder;

    const struct zmk_sensor_event *ev = as_zmk_sensor_event(eh);
    if (!ev || ev->channel_data_size == 0) return ZMK_EV_EVENT_BUBBLE;

    const struct zmk_sensor_config *cfg =
        zmk_sensors_get_config_at_index(ev->sensor_index);
    if (!cfg || cfg->triggers_per_rotation == 0) return ZMK_EV_EVENT_BUBBLE;

    const struct sensor_value *v = &ev->channel_data[0].value;
    const int32_t step =
        (360 / cfg->triggers_per_rotation) * MICRODEGREES_PER_DEGREE;

    remainder += v->val1 * MICRODEGREES_PER_DEGREE + v->val2;
    int32_t steps = remainder / step;
    remainder %= step;

    /* Magnitude only: scrolling up and down both add to the total. */
    scroll_counter_add((uint32_t)abs(steps));
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(scroll_counter_listener, sensor_listener);
ZMK_SUBSCRIPTION(scroll_counter_listener, zmk_sensor_event);

static int scroll_counter_init(void) {
    k_work_init(&persist_work, persist_now);
    /* settings_subsys_init() is called by ZMK at boot; we just register
       above via SETTINGS_STATIC_HANDLER_DEFINE and rely on settings_load()
       happening during ZMK boot. */
    return 0;
}

SYS_INIT(scroll_counter_init, APPLICATION, 80);

/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Based on ZMK's input_processor_temp_layer.c (app/src/pointing/), with an
 * additional requirement that the pointer keeps moving for a while before the
 * layer gets activated, and with that movement threshold graded by how recently
 * a key was tapped. Pointer events themselves are always passed through
 * untouched, so cursor movement stays immediate.
 */

#define DT_DRV_COMPAT zmk_input_processor_delay_temp_layer

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/input/input.h>
#include <drivers/input_processor.h>
#include <zephyr/logging/log.h>
#include <zmk/keymap.h>
#include <zmk/behavior.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/layer_state_changed.h>

#include "zen/delay_temp_layer.h"

#if IS_ENABLED(CONFIG_ZEN_TELEMETRY)
#include "zen_telemetry.h"
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Constants and Types */
#define MAX_LAYERS ZMK_KEYMAP_LAYERS_LEN

struct delay_temp_layer_config {
    int16_t require_prior_idle_ms;
    uint16_t activation_delay_ms;
    uint16_t activation_distance;
    uint16_t activation_distance_after_typing;
    uint16_t typing_window_ms;
    uint16_t movement_gap_ms;
    const uint16_t *excluded_positions;
    size_t num_positions;
    const uint16_t *exit_positions;
    size_t num_exit_positions;
    uint16_t exit_after_release_ms;
    const uint16_t *hold_positions;
    size_t num_hold_positions;
};

struct delay_temp_layer_state {
    uint8_t toggle_layer;
    bool is_active;
    /* Number of hold-positions currently pressed. While non-zero the layer is
     * never deactivated by this processor. */
    uint8_t held_keys;
    /* Set by zip_delay_temp_layer_set_lock(). While set, only an unlock (or the
     * layer being turned off by something else) takes the layer down: no
     * timeout, click release, hold-key release or other key press does. */
    bool locked;
    /* Set by zip_delay_temp_layer_keep(). Until then a hold-key release leaves
     * the layer on and lets the timeout take it down instead. */
    int64_t keep_until_ms;
    int64_t last_tapped_timestamp;
    /* Current movement burst */
    int64_t burst_start_ms;
    int64_t last_event_ms;
    uint32_t burst_distance;
};

struct delay_temp_layer_data {
    const struct device *dev;
    struct k_mutex lock;
    struct delay_temp_layer_state state;
};

/* Static Work Queue Items */
static struct k_work_delayable layer_disable_works[MAX_LAYERS];

/* Position Search */
static bool position_in_list(const uint16_t *positions, size_t num_positions, uint32_t position) {
    if (!positions || !num_positions) {
        return false;
    }

    const uint16_t *end = positions + num_positions;
    for (const uint16_t *pos = positions; pos < end; pos++) {
        if (*pos == position) {
            return true;
        }
    }

    return false;
}

/* Timing Check */
static bool should_quick_tap(const struct delay_temp_layer_config *config, int64_t last_tapped,
                             int64_t current_time) {
    return (last_tapped + config->require_prior_idle_ms) > current_time;
}

/* Layer State Management */
static void update_layer_state(struct delay_temp_layer_state *state, bool activate) {
    if (state->is_active == activate) {
        return;
    }

    state->is_active = activate;
    if (activate) {
        zmk_keymap_layer_activate(state->toggle_layer);
        LOG_DBG("Layer %d activated", state->toggle_layer);
    } else {
        zmk_keymap_layer_deactivate(state->toggle_layer);
        LOG_DBG("Layer %d deactivated", state->toggle_layer);
    }
}

/* Mirror of state.locked for readers on other threads (telemetry). */
static atomic_t locked_flag;

static void set_locked(struct delay_temp_layer_state *state, bool locked) {
    if (state->locked == locked) {
        return;
    }

    state->locked = locked;
    atomic_set(&locked_flag, locked ? 1 : 0);

#if IS_ENABLED(CONFIG_ZEN_TELEMETRY)
    /* Locking a layer that is already on changes no layer, so no layer event
     * would tell the host. The lock rides in the snapshot instead. */
    zen_telemetry_request_snapshot();
#endif
}

struct layer_state_action {
    uint8_t layer;
    bool activate;
};

K_MSGQ_DEFINE(delay_temp_layer_action_msgq, sizeof(struct layer_state_action),
              CONFIG_ZMK_INPUT_PROCESSOR_DELAY_TEMP_LAYER_MAX_ACTION_EVENTS, 4);

static void layer_action_work_cb(struct k_work *work) {

    const struct device *dev = DEVICE_DT_INST_GET(0);
    struct delay_temp_layer_data *data = (struct delay_temp_layer_data *)dev->data;

    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        LOG_ERR("Error locking for updating %d", ret);
        return;
    }

    struct layer_state_action action;

    while (k_msgq_get(&delay_temp_layer_action_msgq, &action, K_MSEC(10)) >= 0) {
        if (!action.activate) {
            if (data->state.locked) {
                LOG_DBG("Locked, keeping layer %d", action.layer);
            } else if (data->state.held_keys > 0) {
                LOG_DBG("Hold key pressed, keeping layer %d", action.layer);
            } else if (zmk_keymap_layer_active(action.layer)) {
                update_layer_state(&data->state, false);
            }
        } else {
            update_layer_state(&data->state, true);
        }
    }

    k_mutex_unlock(&data->lock);
}

static K_WORK_DEFINE(layer_action_work, layer_action_work_cb);

/* Work Queue Callback */
static void layer_disable_callback(struct k_work *work) {
    struct k_work_delayable *d_work = k_work_delayable_from_work(work);
    int layer_index = ARRAY_INDEX(layer_disable_works, d_work);

    struct layer_state_action action = {.layer = layer_index, .activate = false};

    k_msgq_put(&delay_temp_layer_action_msgq, &action, K_MSEC(10));
    k_work_submit(&layer_action_work);
}

/* Event Handlers */
static int handle_layer_state_changed(const struct device *dev, const zmk_event_t *eh) {
    struct delay_temp_layer_data *data = (struct delay_temp_layer_data *)dev->data;
    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }
    if (!zmk_keymap_layer_active(zmk_keymap_layer_index_to_id(data->state.toggle_layer))) {
        LOG_DBG("Deactivating layer that was activated by this processor");
        data->state.is_active = false;
        /* Leaving the layer some other way (e.g. releasing a &mo 1) ends a lock
         * too, so a lock never outlives the layer it was holding on. */
        set_locked(&data->state, false);
        k_work_cancel_delayable(&layer_disable_works[data->state.toggle_layer]);
    }
    ret = k_mutex_unlock(&data->lock);
    if (ret < 0) {
        return ret;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

static int handle_position_state_changed(const struct device *dev, const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    const struct delay_temp_layer_config *cfg = dev->config;
    const bool is_exit_position =
        cfg->exit_after_release_ms > 0 &&
        position_in_list(cfg->exit_positions, cfg->num_exit_positions, ev->position);
    const bool is_hold_position =
        position_in_list(cfg->hold_positions, cfg->num_hold_positions, ev->position);

    if (!ev->state && !is_exit_position && !is_hold_position) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    struct delay_temp_layer_data *data = (struct delay_temp_layer_data *)dev->data;
    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }

    struct k_work_delayable *disable_work = &layer_disable_works[data->state.toggle_layer];

    if (is_hold_position) {
        /* Hold key: the layer stays on for as long as it is held, no matter how
         * long the pointer rests or which other keys are pressed, and goes off
         * the moment it is released. */
        if (ev->state) {
            if (data->state.held_keys < UINT8_MAX) {
                data->state.held_keys++;
            }
            if (data->state.is_active) {
                k_work_cancel_delayable(disable_work);
            }
        } else {
            if (data->state.held_keys > 0) {
                data->state.held_keys--;
            }
            if (data->state.held_keys == 0 && data->state.is_active && !data->state.locked) {
                const int64_t keep_ms = data->state.keep_until_ms - k_uptime_get();
                if (keep_ms > 0) {
                    /* Whether this listener or the key's own binding sees the
                     * release first is a matter of link order. If the binding
                     * went first and asked to keep the layer, honour that. */
                    LOG_DBG("Hold key released, keeping layer for %d ms", (int)keep_ms);
                    k_work_reschedule(disable_work, K_MSEC(keep_ms));
                } else {
                    LOG_DBG("Hold key released, deactivating layer");
                    k_work_cancel_delayable(disable_work);
                    update_layer_state(&data->state, false);
                }
            }
        }
    } else if (!ev->state) {
        /* Releasing a click: leave the layer shortly unless the pointer moves or
         * the click is pressed again (double click) before then. */
        if (data->state.is_active && !data->state.locked) {
            k_work_reschedule(disable_work, K_MSEC(cfg->exit_after_release_ms));
        }
    } else if (data->state.is_active && is_exit_position) {
        /* Keep the layer while a click is held, e.g. dragging right after a click. */
        k_work_cancel_delayable(disable_work);
    } else if (data->state.is_active && cfg->excluded_positions && cfg->num_positions > 0) {
        if (!position_in_list(cfg->excluded_positions, cfg->num_positions, ev->position)) {
            if (data->state.locked) {
                LOG_DBG("Position not excluded, but locked, keeping layer");
            } else if (data->state.held_keys > 0) {
                LOG_DBG("Position not excluded, but hold key pressed, keeping layer");
            } else {
                LOG_DBG("Position not excluded, deactivating layer");
                update_layer_state(&data->state, false);
            }
        }
    }

    k_mutex_unlock(&data->lock);

    return ZMK_EV_EVENT_BUBBLE;
}

static int handle_keycode_state_changed(const struct device *dev, const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (!ev->state) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    struct delay_temp_layer_data *data = (struct delay_temp_layer_data *)dev->data;

    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }

    data->state.last_tapped_timestamp = ev->timestamp;

    ret = k_mutex_unlock(&data->lock);
    if (ret < 0) {
        return ret;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

static int handle_state_changed_dispatcher(const struct device *dev, const zmk_event_t *eh) {
    if (as_zmk_layer_state_changed(eh) != NULL) {
        return handle_layer_state_changed(dev, eh);
    } else if (as_zmk_position_state_changed(eh) != NULL) {
        return handle_position_state_changed(dev, eh);
    } else if (as_zmk_keycode_state_changed(eh) != NULL) {
        return handle_keycode_state_changed(dev, eh);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

#define DISPATCH_EVENT(inst)                                                                       \
    {                                                                                              \
        int err = handle_state_changed_dispatcher(DEVICE_DT_INST_GET(inst), eh);                   \
        if (err < 0) {                                                                             \
            return err;                                                                            \
        }                                                                                          \
    }

static int handle_event_dispatcher(const zmk_event_t *eh) {
    DT_INST_FOREACH_STATUS_OKAY(DISPATCH_EVENT)

    return 0;
}

/* Driver Implementation */
static int delay_temp_layer_handle_event(const struct device *dev, struct input_event *event,
                                         uint32_t param1, uint32_t param2,
                                         struct zmk_input_processor_state *state) {
    if (param1 >= MAX_LAYERS) {
        LOG_ERR("Invalid layer index: %d", param1);
        return -EINVAL;
    }

    /* Only X/Y movement drives the layer, everything else just passes through. */
    if (event->type != INPUT_EV_REL ||
        (event->code != INPUT_REL_X && event->code != INPUT_REL_Y)) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    struct delay_temp_layer_data *data = (struct delay_temp_layer_data *)dev->data;

    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }

    const struct delay_temp_layer_config *cfg = dev->config;

    data->state.toggle_layer = param1;

    const int64_t now = k_uptime_get();

    /* A long enough pause between events starts a new movement burst. */
    if ((now - data->state.last_event_ms) >= cfg->movement_gap_ms) {
        data->state.burst_start_ms = now;
        data->state.burst_distance = 0;
    }
    data->state.last_event_ms = now;
    data->state.burst_distance += (event->value < 0) ? -event->value : event->value;

    const bool moved_long_enough =
        (now - data->state.burst_start_ms) >= (int64_t)cfg->activation_delay_ms;

    /* The same small movement means opposite things depending on context: brushing
     * the ball mid-sentence is an accident, nudging it after a pause is intent. So
     * pick the distance threshold from how recently a key was tapped. */
    const bool recently_typed =
        cfg->typing_window_ms > 0 &&
        (now - data->state.last_tapped_timestamp) < (int64_t)cfg->typing_window_ms;
    const uint16_t required_distance =
        (recently_typed && cfg->activation_distance_after_typing > 0)
            ? cfg->activation_distance_after_typing
            : cfg->activation_distance;

    const bool moved_far_enough =
        required_distance == 0 || data->state.burst_distance >= required_distance;

    if (!data->state.is_active && moved_long_enough && moved_far_enough &&
        !should_quick_tap(cfg, data->state.last_tapped_timestamp, now)) {
        struct layer_state_action action = {.layer = param1, .activate = true};

        k_msgq_put(&delay_temp_layer_action_msgq, &action, K_MSEC(10));
        k_work_submit(&layer_action_work);
    }

    if (param2 > 0 && !data->state.locked) {
        k_work_reschedule(&layer_disable_works[param1], K_MSEC(param2));
    }

    k_mutex_unlock(&data->lock);

    return ZMK_INPUT_PROC_CONTINUE;
}

static int delay_temp_layer_init(const struct device *dev) {
    struct delay_temp_layer_data *data = (struct delay_temp_layer_data *)dev->data;
    k_mutex_init(&data->lock);

    for (int i = 0; i < MAX_LAYERS; i++) {
        k_work_init_delayable(&layer_disable_works[i], layer_disable_callback);
    }

    return 0;
}

/* Lock API, used by the zmk,behavior-delay-temp-layer-lock behavior */
int zip_delay_temp_layer_set_lock(uint8_t layer, bool lock) {
    if (layer >= MAX_LAYERS) {
        return -EINVAL;
    }

    const struct device *dev = DEVICE_DT_INST_GET(0);
    struct delay_temp_layer_data *data = (struct delay_temp_layer_data *)dev->data;

    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }

    k_work_cancel_delayable(&layer_disable_works[data->state.toggle_layer]);

    if (lock) {
        /* Turn the layer (back) on as well: the key that locks may have just
         * been released as a hold key, which takes the layer down first. */
        data->state.toggle_layer = layer;
        update_layer_state(&data->state, true);
        set_locked(&data->state, true);
        LOG_DBG("Layer %d locked", layer);
    } else {
        set_locked(&data->state, false);
        if (data->state.is_active) {
            update_layer_state(&data->state, false);
        }
        LOG_DBG("Layer %d unlocked", layer);
    }

    k_mutex_unlock(&data->lock);
    return 0;
}

bool zip_delay_temp_layer_is_locked(void) { return atomic_get(&locked_flag) != 0; }

int zip_delay_temp_layer_keep(uint8_t layer, uint16_t ms) {
    if (layer >= MAX_LAYERS) {
        return -EINVAL;
    }

    const struct device *dev = DEVICE_DT_INST_GET(0);
    struct delay_temp_layer_data *data = (struct delay_temp_layer_data *)dev->data;

    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }

    if (!data->state.locked) {
        data->state.toggle_layer = layer;
        update_layer_state(&data->state, true);
        data->state.keep_until_ms = k_uptime_get() + ms;
        k_work_reschedule(&layer_disable_works[layer], K_MSEC(ms));
        LOG_DBG("Layer %d kept for %d ms", layer, ms);
    }

    k_mutex_unlock(&data->lock);
    return 0;
}

/* Driver API */
static const struct zmk_input_processor_driver_api delay_temp_layer_driver_api = {
    .handle_event = delay_temp_layer_handle_event,
};

/* Event Listeners Conditions */
#define NEEDS_POSITION_HANDLERS(n, ...)                                                            \
    (DT_INST_PROP_HAS_IDX(n, excluded_positions, 0) ||                                             \
     DT_INST_PROP_HAS_IDX(n, exit_after_release_positions, 0) ||                                   \
     DT_INST_PROP_HAS_IDX(n, hold_positions, 0))
#define NEEDS_KEYCODE_HANDLERS(n, ...)                                                             \
    ((DT_INST_PROP_OR(n, require_prior_idle_ms, 0) > 0) ||                                         \
     (DT_INST_PROP_OR(n, typing_window_ms, 0) > 0))

/* Event Handlers Registration */
ZMK_LISTENER(processor_delay_temp_layer, handle_event_dispatcher);
ZMK_SUBSCRIPTION(processor_delay_temp_layer, zmk_layer_state_changed);

/* Individual Subscriptions */
#if DT_INST_FOREACH_STATUS_OKAY_VARGS(NEEDS_POSITION_HANDLERS, ||)
ZMK_SUBSCRIPTION(processor_delay_temp_layer, zmk_position_state_changed);
#endif

#if DT_INST_FOREACH_STATUS_OKAY_VARGS(NEEDS_KEYCODE_HANDLERS, ||)
ZMK_SUBSCRIPTION(processor_delay_temp_layer, zmk_keycode_state_changed);
#endif

/* Device Instantiation */
#define DELAY_TEMP_LAYER_INST(n)                                                                   \
    static struct delay_temp_layer_data processor_delay_temp_layer_data_##n = {};                  \
    static const uint16_t excluded_positions_##n[] = DT_INST_PROP(n, excluded_positions);          \
    static const uint16_t exit_positions_##n[] = DT_INST_PROP(n, exit_after_release_positions);    \
    static const uint16_t hold_positions_##n[] = DT_INST_PROP(n, hold_positions);                  \
    static const struct delay_temp_layer_config processor_delay_temp_layer_config_##n = {          \
        .require_prior_idle_ms = DT_INST_PROP_OR(n, require_prior_idle_ms, 0),                     \
        .activation_delay_ms = DT_INST_PROP_OR(n, activation_delay_ms, 0),                         \
        .activation_distance = DT_INST_PROP_OR(n, activation_distance, 0),                         \
        .activation_distance_after_typing =                                                        \
            DT_INST_PROP_OR(n, activation_distance_after_typing, 0),                               \
        .typing_window_ms = DT_INST_PROP_OR(n, typing_window_ms, 0),                               \
        .movement_gap_ms = DT_INST_PROP_OR(n, movement_gap_ms, 50),                                \
        .excluded_positions = excluded_positions_##n,                                              \
        .num_positions = DT_INST_PROP_LEN(n, excluded_positions),                                  \
        .exit_positions = exit_positions_##n,                                                      \
        .num_exit_positions = DT_INST_PROP_LEN(n, exit_after_release_positions),                   \
        .exit_after_release_ms = DT_INST_PROP_OR(n, exit_after_release_ms, 0),                     \
        .hold_positions = hold_positions_##n,                                                      \
        .num_hold_positions = DT_INST_PROP_LEN(n, hold_positions),                                 \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, delay_temp_layer_init, NULL, &processor_delay_temp_layer_data_##n,    \
                          &processor_delay_temp_layer_config_##n, POST_KERNEL,                     \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &delay_temp_layer_driver_api);

DT_INST_FOREACH_STATUS_OKAY(DELAY_TEMP_LAYER_INST)

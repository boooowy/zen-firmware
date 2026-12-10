/*
 * SPDX-License-Identifier: MIT
 *
 * Locks or unlocks the auto-mouse layer of zip_delay_temp_layer.
 * Parameter: 1 = lock, 0 = unlock, 2 = toggle on a double tap (a single tap
 * does nothing). The layer comes from the node's `layer`.
 */

#define DT_DRV_COMPAT zmk_behavior_delay_temp_layer_lock

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include "zen/delay_temp_layer.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Binding parameter values */
#define ML_LOCK_OFF 0
#define ML_LOCK_ON 1
#define ML_LOCK_DOUBLE_TAP 2

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

struct behavior_dtl_lock_config {
    uint8_t layer;
    uint16_t double_tap_ms;
};

struct behavior_dtl_lock_data {
    /* Uptime of a first tap still waiting for its second, 0 when none is. */
    int64_t first_tap_ms;
};

static int toggle_on_double_tap(const struct behavior_dtl_lock_config *cfg,
                                struct behavior_dtl_lock_data *data) {
    const int64_t now = k_uptime_get();

    if (data->first_tap_ms != 0 && (now - data->first_tap_ms) <= cfg->double_tap_ms) {
        /* Forget the pair, so a third tap starts over instead of toggling back. */
        data->first_tap_ms = 0;
        return zip_delay_temp_layer_set_lock(cfg->layer, !zip_delay_temp_layer_is_locked());
    }

    data->first_tap_ms = now;
    /* The second tap has to land on this binding again, so the layer must
     * outlive the release of the first one. */
    return zip_delay_temp_layer_keep(cfg->layer, cfg->double_tap_ms);
}

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_dtl_lock_config *cfg = dev->config;

    int ret;
    if (binding->param1 == ML_LOCK_DOUBLE_TAP) {
        ret = toggle_on_double_tap(cfg, dev->data);
    } else {
        ret = zip_delay_temp_layer_set_lock(cfg->layer, binding->param1 != ML_LOCK_OFF);
    }
    if (ret < 0) {
        LOG_ERR("Lock action %d on layer %d failed: %d", binding->param1, cfg->layer, ret);
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_dtl_lock_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
};

#define DTL_LOCK_INST(n)                                                                           \
    static const struct behavior_dtl_lock_config behavior_dtl_lock_config_##n = {                  \
        .layer = DT_INST_PROP(n, layer),                                                           \
        .double_tap_ms = DT_INST_PROP(n, double_tap_ms),                                           \
    };                                                                                             \
    static struct behavior_dtl_lock_data behavior_dtl_lock_data_##n = {};                          \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, &behavior_dtl_lock_data_##n,                            \
                            &behavior_dtl_lock_config_##n, POST_KERNEL,                            \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_dtl_lock_driver_api);

DT_INST_FOREACH_STATUS_OKAY(DTL_LOCK_INST)

#endif

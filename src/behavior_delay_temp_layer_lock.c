/*
 * SPDX-License-Identifier: MIT
 *
 * Locks or unlocks the auto-mouse layer of zip_delay_temp_layer.
 * Parameter: 1 = lock, 0 = unlock. The layer comes from the node's `layer`.
 */

#define DT_DRV_COMPAT zmk_behavior_delay_temp_layer_lock

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include "zen/delay_temp_layer.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

struct behavior_dtl_lock_config {
    uint8_t layer;
};

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_dtl_lock_config *cfg = dev->config;

    int ret = zip_delay_temp_layer_set_lock(cfg->layer, binding->param1 != 0);
    if (ret < 0) {
        LOG_ERR("Failed to %s layer %d: %d", binding->param1 ? "lock" : "unlock", cfg->layer,
                ret);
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
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &behavior_dtl_lock_config_##n, POST_KERNEL,       \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_dtl_lock_driver_api);

DT_INST_FOREACH_STATUS_OKAY(DTL_LOCK_INST)

#endif

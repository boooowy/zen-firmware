/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Lock (true) or unlock (false) the auto-mouse layer of the
 * zmk,input-processor-delay-temp-layer processor.
 *
 * Locking turns the layer on and keeps it on: the processor's timeout, click
 * release, hold-key release and other key presses no longer turn it off.
 * Unlocking turns it off. Turning the layer off some other way, e.g. by
 * releasing a &mo for it, also ends the lock. */
int zip_delay_temp_layer_set_lock(uint8_t layer, bool lock);

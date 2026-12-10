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

/* True while the auto-mouse layer is locked. Safe from any thread. */
bool zip_delay_temp_layer_is_locked(void);

/* Keep the auto-mouse layer on for another `ms` milliseconds, turning it back
 * on if it has just gone off. Does nothing while locked.
 *
 * The lock behavior calls this after the first tap of a double tap: the key is
 * a hold key, so releasing it takes the layer down, and without the layer the
 * second tap would never reach the binding that completes the double tap. */
int zip_delay_temp_layer_keep(uint8_t layer, uint16_t ms);

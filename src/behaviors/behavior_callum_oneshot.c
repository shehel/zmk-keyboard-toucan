/*
 * Callum-style oneshot modifiers for ZMK.
 *
 * Port of users/shehel/oneshot.c (from callum-oakley's QMK userspace) used on the Kyria.
 * No timers:
 *   - hold the key and use it like a normal modifier, or
 *   - tap it and the modifier is queued until the next non-modifier key is released.
 *   - activating one of the `cancel-layers` (NAV / SYM) cancels a queued/held modifier.
 *   - modifier keys (including other oneshots) don't consume a queued modifier, so they stack.
 *
 * Usage:  &osm LGUI   (param = modifier keycode, LCTRL..RGUI)
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_callum_oneshot

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <drivers/behavior.h>
#include <zephyr/logging/log.h>

#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/keys.h>
#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

enum oneshot_state {
    OS_UP_UNQUEUED, // idle
    OS_UP_QUEUED,   // tapped, waiting for the next key
    OS_DOWN_UNUSED, // held, nothing pressed yet
    OS_DOWN_USED,   // held, another key was used -> acts as a normal modifier
};

#define NUM_MODS 8 // LCTRL, LSHFT, LALT, LGUI, RCTRL, RSHFT, RALT, RGUI

static enum oneshot_state states[NUM_MODS];
static uint32_t cancel_layers_mask;

struct behavior_callum_oneshot_config {
    uint32_t cancel_layers_mask;
};

static int mod_index(uint32_t param) {
    uint16_t page = ZMK_HID_USAGE_PAGE(param);
    uint16_t id = ZMK_HID_USAGE_ID(param);
    if (page == 0) {
        page = HID_USAGE_KEY;
    }
    if (page != HID_USAGE_KEY || id < HID_USAGE_KEY_KEYBOARD_LEFTCONTROL ||
        id > HID_USAGE_KEY_KEYBOARD_RIGHT_GUI) {
        return -1;
    }
    return id - HID_USAGE_KEY_KEYBOARD_LEFTCONTROL;
}

static void set_mod(int idx, bool pressed, int64_t timestamp) {
    uint32_t encoded = ZMK_HID_USAGE(HID_USAGE_KEY, (HID_USAGE_KEY_KEYBOARD_LEFTCONTROL + idx));
    raise_zmk_keycode_state_changed_from_encoded(encoded, pressed, timestamp);
}

static int on_oneshot_pressed(struct zmk_behavior_binding *binding,
                              struct zmk_behavior_binding_event event) {
    int idx = mod_index(binding->param1);
    if (idx < 0) {
        LOG_ERR("callum oneshot: 0x%08X is not a modifier", binding->param1);
        return ZMK_BEHAVIOR_OPAQUE;
    }
    // Trigger keydown
    if (states[idx] == OS_UP_UNQUEUED) {
        set_mod(idx, true, event.timestamp);
    }
    states[idx] = OS_DOWN_UNUSED;
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_oneshot_released(struct zmk_behavior_binding *binding,
                               struct zmk_behavior_binding_event event) {
    int idx = mod_index(binding->param1);
    if (idx < 0) {
        return ZMK_BEHAVIOR_OPAQUE;
    }
    // Trigger keyup
    switch (states[idx]) {
    case OS_DOWN_UNUSED:
        // Not used while held: queue it for the next key.
        states[idx] = OS_UP_QUEUED;
        break;
    case OS_DOWN_USED:
        // Used while held: release like a normal modifier.
        states[idx] = OS_UP_UNQUEUED;
        set_mod(idx, false, event.timestamp);
        break;
    default:
        break;
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_callum_oneshot_driver_api = {
    .binding_pressed = on_oneshot_pressed,
    .binding_released = on_oneshot_released,
};

static int callum_oneshot_listener(const zmk_event_t *eh) {
    const struct zmk_layer_state_changed *layer_ev = as_zmk_layer_state_changed(eh);
    if (layer_ev != NULL) {
        // Cancel keys = layer keys (NAV / SYM): cancel on their keydown (layer activation).
        if (layer_ev->state && (BIT(layer_ev->layer) & cancel_layers_mask)) {
            for (int i = 0; i < NUM_MODS; i++) {
                if (states[i] != OS_UP_UNQUEUED) {
                    states[i] = OS_UP_UNQUEUED;
                    set_mod(i, false, layer_ev->timestamp);
                }
            }
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    // Ignored keys: modifiers (incl. the ones this behavior sends itself), so mods stack.
    if (is_mod(ev->usage_page, ev->keycode)) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    // Only non-ignored keyups count as "using" the modifier.
    if (ev->state) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    const int64_t timestamp = ev->timestamp;
    for (int i = 0; i < NUM_MODS; i++) {
        switch (states[i]) {
        case OS_DOWN_UNUSED:
            states[i] = OS_DOWN_USED;
            break;
        case OS_UP_QUEUED:
            states[i] = OS_UP_UNQUEUED;
            set_mod(i, false, timestamp);
            break;
        default:
            break;
        }
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(behavior_callum_oneshot, callum_oneshot_listener);
ZMK_SUBSCRIPTION(behavior_callum_oneshot, zmk_keycode_state_changed);
ZMK_SUBSCRIPTION(behavior_callum_oneshot, zmk_layer_state_changed);

static int behavior_callum_oneshot_init(const struct device *dev) {
    const struct behavior_callum_oneshot_config *cfg = dev->config;
    cancel_layers_mask |= cfg->cancel_layers_mask;
    return 0;
}

#define LAYER_BIT(node_id, prop, idx) | BIT(DT_PROP_BY_IDX(node_id, prop, idx))

#define CALLUM_OS_INST(n)                                                                          \
    static const struct behavior_callum_oneshot_config behavior_callum_oneshot_config_##n = {      \
        .cancel_layers_mask = 0 DT_INST_FOREACH_PROP_ELEM(n, cancel_layers, LAYER_BIT),            \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, behavior_callum_oneshot_init, NULL, NULL,                           \
                            &behavior_callum_oneshot_config_##n, POST_KERNEL,                      \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                                   \
                            &behavior_callum_oneshot_driver_api);

DT_INST_FOREACH_STATUS_OKAY(CALLUM_OS_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */

/*
 * Copyright (c) 2025 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>

#include <zephyr/init.h>

#include <zmk/stdlib.h>
#include <zmk/split/transport/central.h>
#include <zmk/split/central.h>
#include <zmk/hid_indicators_types.h>
#include <zmk/pointing/input_split.h>

#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/sensor_event.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_STATUS_REPORTING)
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/workqueue.h>
#if IS_ENABLED(CONFIG_ZMK_WPM)
#include <zmk/wpm.h>
#endif
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_STATUS_REPORTING)

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

const struct zmk_split_transport_central *active_transport;

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)

static uint8_t peripheral_battery_levels[ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT] = {0};

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)

int zmk_split_transport_central_peripheral_event_handler(
    const struct zmk_split_transport_central *transport, uint8_t source,
    struct zmk_split_transport_peripheral_event ev) {
    if (transport != active_transport) {
        // Ignoring events from non-active transport
        LOG_WRN("Ignoring peripheral event from non-active transport");
        return -EINVAL;
    }
    switch (ev.type) {
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_KEY_POSITION_EVENT: {
        struct zmk_position_state_changed state_ev = {.source = source,
                                                      .position =
                                                          ev.data.key_position_event.position,
                                                      .state = ev.data.key_position_event.pressed,
                                                      .timestamp = k_uptime_get()};
        return raise_zmk_position_state_changed(state_ev);
    }
#if IS_ENABLED(CONFIG_ZMK_INPUT_SPLIT)
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_INPUT_EVENT: {
        return zmk_input_split_report_peripheral_event(
            ev.data.input_event.reg, ev.data.input_event.type, ev.data.input_event.code,
            ev.data.input_event.value, ev.data.input_event.sync);
    }
#endif // IS_ENABLED(CONFIG_ZMK_POINTING)
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_BATTERY_EVENT: {
        struct zmk_peripheral_battery_state_changed battery_ev = {
            .source = source,
            .state_of_charge = ev.data.battery_event.level,
        };
        peripheral_battery_levels[source] = ev.data.battery_event.level;
        return raise_zmk_peripheral_battery_state_changed(battery_ev);
    }
#endif
    case ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_SENSOR_EVENT: {
        struct zmk_sensor_event sensor_ev = {.sensor_index = ev.data.sensor_event.sensor_index,
                                             .channel_data_size = 1,
                                             .timestamp = k_uptime_get()};

        sensor_ev.channel_data[0] = ev.data.sensor_event.channel_data;

        return raise_zmk_sensor_event(sensor_ev);
    }
    default:
        LOG_WRN("GOT AN UNKNOWN EVENT TYPE %d", ev.type);
        return -ENOTSUP;
    }
}

int zmk_split_central_invoke_behavior(uint8_t source, struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event, bool state) {
    if (!active_transport || !active_transport->api || !active_transport->api->send_command) {
        return -ENODEV;
    }

    struct zmk_split_transport_central_command command =
        (struct zmk_split_transport_central_command){
            .type = ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_INVOKE_BEHAVIOR,
            .data =
                {
                    .invoke_behavior =
                        {
                            .param1 = binding->param1,
                            .param2 = binding->param2,
                            .position = event.position,
                            .event_source = event.source,
                            .state = state ? 1 : 0,
                        },
                },
        };

    const size_t payload_dev_size = sizeof(command.data.invoke_behavior.behavior_dev);
    if (strlcpy(command.data.invoke_behavior.behavior_dev, binding->behavior_dev,
                payload_dev_size) >= payload_dev_size) {
        LOG_ERR("Truncated behavior label %s to %s before invoking peripheral behavior",
                binding->behavior_dev, command.data.invoke_behavior.behavior_dev);
    }

    return active_transport->api->send_command(source, command);
};

#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS)

int zmk_split_central_update_hid_indicator(zmk_hid_indicators_t indicators) {
    if (!active_transport || !active_transport->api ||
        !active_transport->api->get_available_source_ids || !active_transport->api->send_command) {
        return -ENODEV;
    }

    uint8_t source_ids[ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT];

    int ret = active_transport->api->get_available_source_ids(source_ids);

    if (ret < 0) {
        return ret;
    }

    struct zmk_split_transport_central_command command =
        (struct zmk_split_transport_central_command){
            .type = ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_SET_HID_INDICATORS,
            .data =
                {
                    .set_hid_indicators =
                        {
                            .indicators = indicators,
                        },
                },
        };

    for (size_t i = 0; i < ret; i++) {
        ret = active_transport->api->send_command(source_ids[i], command);
        if (ret < 0) {
            return ret;
        }
    }

    return 0;
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_HID_INDICATORS)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_STATUS_REPORTING)

int zmk_split_central_broadcast_peripheral_status(void) {
    if (!active_transport || !active_transport->api ||
        !active_transport->api->get_available_source_ids || !active_transport->api->send_command) {
        return -ENODEV;
    }

    uint8_t source_ids[ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT];

    int ret = active_transport->api->get_available_source_ids(source_ids);
    if (ret < 0) {
        return ret;
    }

    const size_t available = (size_t)ret;

    struct zmk_split_transport_central_command command =
        (struct zmk_split_transport_central_command){
            .type = ZMK_SPLIT_TRANSPORT_CENTRAL_CMD_TYPE_SET_PERIPHERAL_STATUS,
            .data = {.set_peripheral_status = {
                         .layer_index = zmk_keymap_highest_layer_active(),
                         .endpoint_transport = zmk_endpoint_get_selected().transport,
                     }},
        };

#if IS_ENABLED(CONFIG_ZMK_BLE)
    command.data.set_peripheral_status.active_profile_index = zmk_ble_active_profile_index();
    if (zmk_ble_active_profile_is_connected()) {
        command.data.set_peripheral_status.profile_flags |= ZMK_SPLIT_STATUS_PROFILE_CONNECTED;
    }
    if (!zmk_ble_active_profile_is_open()) {
        command.data.set_peripheral_status.profile_flags |= ZMK_SPLIT_STATUS_PROFILE_BONDED;
    }
#endif // IS_ENABLED(CONFIG_ZMK_BLE)

#if IS_ENABLED(CONFIG_ZMK_WPM)
    command.data.set_peripheral_status.wpm = (uint8_t)CLAMP(zmk_wpm_get_state(), 0, UINT8_MAX);
#endif // IS_ENABLED(CONFIG_ZMK_WPM)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    // peripheral_battery_levels is sized by the (config dependent) peripheral count, the
    // payload by the fixed wire constant. Copy whichever is smaller and leave the rest zeroed.
    const size_t battery_count =
        MIN(ARRAY_SIZE(peripheral_battery_levels), ZMK_SPLIT_STATUS_MAX_PERIPHERALS);
    memcpy(command.data.set_peripheral_status.battery_levels, peripheral_battery_levels,
           battery_count);
#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)

    for (size_t i = 0; i < available; i++) {
        // get_available_source_ids only returns connected peripherals, so the array index
        // is not the source id. Tell each peripheral its own id, so it can pick its own
        // entry out of battery_levels.
        command.data.set_peripheral_status.source = source_ids[i];

        int send_ret = active_transport->api->send_command(source_ids[i], command);
        if (send_ret < 0) {
            LOG_WRN("Failed to send status to peripheral %d (%d)", source_ids[i], send_ret);
            ret = send_ret;
        }
    }

    return ret < 0 ? ret : 0;
}

static void peripheral_status_broadcast_work_cb(struct k_work *work) {
    zmk_split_central_broadcast_peripheral_status();

    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), dwork,
                              K_SECONDS(CONFIG_ZMK_SPLIT_PERIPHERAL_STATUS_INTERVAL_S));
}

static K_WORK_DELAYABLE_DEFINE(peripheral_status_broadcast_work,
                               peripheral_status_broadcast_work_cb);

// Battery levels and WPM ride the periodic tick rather than their own events: WPM changes
// once a second, and a BLE write plus an ePaper refresh at that rate is not worth it.
static int peripheral_status_broadcast_init(void) {
    k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &peripheral_status_broadcast_work,
                              K_SECONDS(CONFIG_ZMK_SPLIT_PERIPHERAL_STATUS_INTERVAL_S));
    return 0;
}

SYS_INIT(peripheral_status_broadcast_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

// Layer and endpoint changes are pushed immediately; they have to feel instant.
static int peripheral_status_listener_cb(const zmk_event_t *eh) {
    zmk_split_central_broadcast_peripheral_status();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(peripheral_status_listener, peripheral_status_listener_cb);
ZMK_SUBSCRIPTION(peripheral_status_listener, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(peripheral_status_listener, zmk_endpoint_changed);
#if IS_ENABLED(CONFIG_ZMK_BLE)
ZMK_SUBSCRIPTION(peripheral_status_listener, zmk_ble_active_profile_changed);
#endif

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_PERIPHERAL_STATUS_REPORTING)

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)

int zmk_split_central_get_peripheral_battery_level(uint8_t source, uint8_t *level) {
    if (source >= ARRAY_SIZE(peripheral_battery_levels)) {
        return -EINVAL;
    }

    *level = peripheral_battery_levels[source];
    return 0;
}

#endif // IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)

static int select_first_available_transport(void) {
    // Transports are sorted by priority, so find the first
    // One that's available, and enable it. Any transport that
    // Doesn't support `get_status` is assumed to be always
    // available and fully connected.
    STRUCT_SECTION_FOREACH(zmk_split_transport_central, t) {
        if (!t->api->get_status || t->api->get_status().available) {

            if (active_transport == t) {
                LOG_DBG("First available is already selected, moving on");
                return 0;
            }

            if (active_transport && active_transport->api->set_enabled) {
                int err = active_transport->api->set_enabled(false);
                if (err < 0) {
                    LOG_WRN("Error disabling previously selected split transport (%d)", err);
                }
            }

            active_transport = t;
            int err = 0;
            if (active_transport->api->set_enabled) {
                err = active_transport->api->set_enabled(true);
            }

            return err;
        }
    }

    return -ENODEV;
}

static int transport_status_changed_cb(const struct zmk_split_transport_central *central,
                                       struct zmk_split_transport_status status) {
    if (central == active_transport) {
        LOG_DBG("Central at %p changed status: enabled %d, available %d, connections %d", central,
                status.enabled, status.available, status.connections);
        if (status.connections == ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED) {
            return select_first_available_transport();
        }
    } else {
        // Just to be sure, in case a higher priority transport becomes available
        select_first_available_transport();
    }

    return 0;
}

static int central_init(void) {
    STRUCT_SECTION_FOREACH(zmk_split_transport_central, t) {
        if (!t->api->set_status_callback) {
            continue;
        }

        t->api->set_status_callback(transport_status_changed_cb);
    }

    return select_first_available_transport();
}

SYS_INIT(central_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

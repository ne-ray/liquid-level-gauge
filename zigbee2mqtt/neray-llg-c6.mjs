import {deviceAddCustomCluster, enumLookup, numeric} from 'zigbee-herdsman-converters/lib/modernExtend';

const cluster = 'neRayWaterGauge';
const enum8 = 0x30;

export default {
    zigbeeModel: ['NeRay-LLG-C6'],
    model: 'NeRay-LLG-C6',
    vendor: 'NeRay',
    description: 'Water tank level sensor with two float switches',
    extend: [
        // Register the attributes before enumLookup binds and reads the cluster.
        deviceAddCustomCluster(cluster, {
            name: cluster,
            ID: 0xfc6a,
            attributes: {
                waterLevel: {name: 'waterLevel', ID: 0, type: enum8, report: true},
                alarmContacts: {name: 'alarmContacts', ID: 1, type: enum8, write: true, min: 1, max: 4},
                batteryMv: {name: 'batteryMv', ID: 2, type: 0x21, report: true},
            },
            commands: {},
            commandsResponse: {},
        }),
        enumLookup({
            name: 'water_level',
            cluster,
            attribute: 'waterLevel',
            lookup: {low: 1, normal: 2, high: 3, fault: 4},
            description: 'Fault indicates conflicting contacts or no stable reading at startup',
            access: 'STATE_GET',
            reporting: {min: 0, max: 300, change: null},
        }),
        enumLookup({
            name: 'alarm_contacts',
            cluster,
            attribute: 'alarmContacts',
            lookup: {closed_open: 1, open_closed: 2, closed_closed: 3, open_open: 4},
            description: 'Contact states that trigger low and high alarms, lower switch first',
            access: 'ALL',
            entityCategory: 'config',
        }),
        numeric({
            name: 'battery_voltage',
            cluster,
            attribute: 'batteryMv',
            description: 'Battery terminal voltage measured through the divider',
            unit: 'V',
            access: 'STATE_GET',
            entityCategory: 'diagnostic',
            // Reportable change is in the device's native unit (mV).
            reporting: {min: 0, max: 300, change: 20},
            fzConvert: (model, msg) => {
                const mv = msg.data.batteryMv;
                if (mv === undefined) return;
                return {battery_voltage: mv === 0xffff ? null : mv / 1000};
            },
        }),
    ],
};

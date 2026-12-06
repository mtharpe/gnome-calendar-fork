// Run inside the development container: gjs -m extension/tests/test-snooze-actions.js
import {snooze} from '../calendar-reminder-snooze@mtharpe.github.io/snooze.js';

function assert(condition, message) {
    if (!condition)
        throw new Error(message);
}

for (const seconds of [300, 600, -300, 0, 2700]) {
    let captured = null;
    let fallbackCalls = 0;
    let destroyed = 0;
    const notification = {
        source: {
            app: {
                async activate_action(name, parameters) {
                    const target = parameters.get_child_value(0).get_variant();
                    captured = {name, signature: target.get_type_string(), values: target.deepUnpack()};
                },
            },
        },
        destroy() { destroyed++; },
    };
    await snooze(notification, 'event-a', seconds, {activate() { fallbackCalls++; }});
    assert(fallbackCalls === 0, `Selected ${seconds}s was replaced by the default snooze`);
    assert(captured?.name === 'reminder-snooze', 'Wrong app action');
    assert(captured.signature === '(sx)', 'Wrong action parameter type');
    assert(captured.values[0] === 'event-a' && captured.values[1] === seconds,
        `Selected ${seconds}s was not delivered unchanged`);
    assert(destroyed === 0, 'Notification was removed before Calendar acknowledged the snooze');
}

let captured = null;
let destroyed = false;
await snooze({
    source: {activateAction(name, target) { captured = target.deepUnpack(); }},
    destroy() { destroyed = true; },
}, 'event-b', 600, {activate() { throw new Error('Unexpected default action'); }});
assert(captured[0] === 'event-b' && captured[1] === 600, 'Native dispatch changed the snooze');
assert(!destroyed, 'Native dispatch removed the notification before acknowledgement');

let rejected = false;
try {
    await snooze({source: {}, destroy() { throw new Error('Premature removal'); }},
        'event-c', 300, {activate() { throw new Error('Must not substitute 10 minutes'); }});
} catch (error) {
    rejected = /support|available/i.test(error.message);
}
assert(rejected, 'Unavailable action should fail explicitly without substituting a delay');
print('PASS: selected delay preserved on native and compatibility paths; notification awaits Calendar acknowledgement');

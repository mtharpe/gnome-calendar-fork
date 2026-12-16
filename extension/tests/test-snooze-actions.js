// Run inside the development container: gjs -m extension/tests/test-snooze-actions.js
import {snooze, snoozeChoices, describeMinutes, moveStep, sub, CUSTOM_STEPS, CUSTOM_START} from '../calendar-reminder-snooze@mtharpe.github.io/snooze.js';

function assert(condition, message) {
    if (!condition)
        throw new Error(message);
}

for (const seconds of [300, 600, -300, 0, 2700]) {
    let captured = null;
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
    await snooze(notification, 'event-a', seconds);
    assert(captured?.name === 'reminder-snooze', 'Wrong app action');
    assert(captured.signature === '(sx)', 'Wrong action parameter type');
    assert(captured.values[0] === 'event-a' && captured.values[1] === seconds,
        `Selected ${seconds}s was not delivered unchanged`);
    assert(destroyed === 0, 'Notification was removed before Calendar acknowledged the snooze');
}

let capturedName = null;
let captured = null;
let destroyed = false;
await snooze({
    source: {
        activateAction(name, target) {
            capturedName = name;
            captured = target.deepUnpack();
        },
    },
    destroy() { destroyed = true; },
}, 'event-b', 600);
assert(capturedName === 'reminder-snooze', 'Native dispatch used wrong action name');
assert(captured[0] === 'event-b' && captured[1] === 600, 'Native dispatch changed the snooze');
assert(!destroyed, 'Native dispatch removed the notification before acknowledgement');

let nativeRejected = false;
try {
    await snooze({
        source: {
            activateAction() {
                return Promise.reject(new Error('D-Bus activation failed'));
            },
        },
        destroy() { throw new Error('Premature removal'); },
    }, 'event-b-err', 600);
} catch (error) {
    nativeRejected = error.message === 'D-Bus activation failed';
}
assert(nativeRejected, 'Rejected activateAction Promise must propagate from snooze()');

let rejected = false;
try {
    await snooze({source: {}, destroy() { throw new Error('Premature removal'); }},
        'event-c', 300);
} catch (error) {
    rejected = /support|available/i.test(error.message);
}
assert(rejected, 'Unavailable action should fail explicitly without substituting a delay');

// Positional and sequential format specifiers in sub()
assert(sub('%d min', 10) === '10 min', 'sequential %d');
assert(sub('%1$d min', 15) === '15 min', 'positional %1$d');
assert(sub('%2$s %1$s', '1 h', '30 min') === '30 min 1 h', 'reordered positional %2$s %1$s');
assert(describeMinutes(75, () => '%2$s %1$s', (s, p, n) => (n === 1 ? s : p)) === '15 min 1 h',
    'describeMinutes supports reordered positional translations');

// Choice data and stepper logic: every label goes through the supplied gettext.
const seen = [];
const mark = s => { seen.push(s); return `<${s}>`; };
const markN = (s, p, n) => { seen.push(n === 1 ? s : p); return `<${n === 1 ? s : p}>`; };
const rows = snoozeChoices(mark, markN);
assert(rows.length === 1, 'Expected a single row of preset choices');
assert(rows.flat().map(([s]) => s).join() === '-300,0,900',
    'Snooze choices changed');
assert(seen.includes('5 min before') && seen.includes('At start') && seen.includes('%d min'),
    'Untranslated choice label');
assert(rows[0].every(([, l]) => l.startsWith('<')), 'Choice label bypassed gettext');
const plain = (s) => s;
const plainN = (s, p, n) => n === 1 ? s : p;
assert(describeMinutes(45, plain, plainN) === '45 min', 'minutes');
assert(describeMinutes(120, plain, plainN) === '2 h', 'whole hours');
assert(describeMinutes(75, plain, plainN) === '1 h 15 min', 'hours and minutes');
assert(describeMinutes(5, (s) => `T${s}`, plainN) === '5 min', 'unit must not bypass ngettext');
assert(describeMinutes(75, s => s.replace(' ', ' and '), plainN) === '1 h and 15 min',
    'hour/minute joiner must be translatable');
assert(CUSTOM_STEPS[CUSTOM_START] === 45, 'Custom default is 45 min');
assert(moveStep(0, -1) === 0 && moveStep(CUSTOM_STEPS.length - 1, 1) === CUSTOM_STEPS.length - 1,
    'Stepper must clamp');
assert(moveStep(CUSTOM_START, 1) === CUSTOM_START + 1, 'Stepper moves one step');

print('PASS: selected delay preserved on native and compatibility paths; notification awaits Calendar acknowledgement');

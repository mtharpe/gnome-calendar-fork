// Reminder action dispatch and choice data, kept separate from Shell widgets for
// regression tests. Nothing here imports Shell modules; user-visible strings go
// through the gettext functions passed in (the extension's own gettext/ngettext).
import GLib from 'gi://GLib';

// Substitute %d and %s in order or by positional index (%1$s, %2$d). The
// Shell's String.prototype.format is absent under plain gjs, where the tests
// run, so the extension does not depend on it.
export function sub(template, ...args) {
    let i = 0;
    return template.replace(/%(?:(\d+)\$)?[ds]/g, (_match, pos) => {
        const index = pos ? Number(pos) - 1 : i++;
        return String(args[index]);
    });
}

export const AT_START = 0;
export const FIVE_BEFORE_START = -5 * 60;

// Rows of [seconds from now (0 = when the event starts, negative = before start), label]
export function snoozeChoices(_, ngettext) {
    const minutes = n => [n * 60, sub(ngettext('%d min', '%d min', n), n)];
    return [
        [
            [FIVE_BEFORE_START, _('5 min before')],
            [AT_START, _('At start')],
            minutes(15),
        ],
    ];
}

// Custom: minutes, stepped finer for short snoozes
export const CUSTOM_STEPS = [
    ...Array.from({length: 11}, (_v, i) => 5 + i * 5),          // 5 ... 55 min
    ...Array.from({length: 13}, (_v, i) => 60 + i * 15),        // 1 h ... 4 h
    ...Array.from({length: 20}, (_v, i) => 300 + i * 60),       // 5 h ... 24 h
];
export const CUSTOM_START = CUSTOM_STEPS.indexOf(45);

export function describeMinutes(minutes, _, ngettext) {
    if (minutes < 60)
        return sub(ngettext('%d min', '%d min', minutes), minutes);
    const h = Math.floor(minutes / 60), m = minutes % 60;
    const hours = sub(ngettext('%d h', '%d h', h), h);
    if (!m)
        return hours;
    // Translators: hours and minutes together, for example "1 h 30 min"
    return sub(_('%s %s'), hours, sub(ngettext('%d min', '%d min', m), m));
}

export function moveStep(step, delta) {
    return Math.max(0, Math.min(CUSTOM_STEPS.length - 1, step + delta));
}

export async function snooze(notification, key, seconds) {
    const source = notification.source;
    const target = new GLib.Variant('(sx)', [key, seconds]);
    if (typeof source?.activateAction === 'function') {
        await source.activateAction('reminder-snooze', target);
    } else {
        const app = source?.app ?? source?._app;
        if (typeof app?.activate_action !== 'function')
            throw new Error('This notification source does not support the selected snooze action.');
        await app.activate_action('reminder-snooze', new GLib.Variant('av', [target]),
            0, -1, null);
    }
    // Calendar withdraws the notification after saving the snooze. Dispatching
    // the action alone does not prove that a snooze was accepted or persisted.
}

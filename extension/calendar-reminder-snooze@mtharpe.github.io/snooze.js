// Reminder action dispatch, kept separate from Shell widgets for regression tests.
import GLib from 'gi://GLib';

export async function snooze(notification, key, seconds) {
    const source = notification.source;
    const target = new GLib.Variant('(sx)', [key, seconds]);
    if (typeof source?.activateAction === 'function') {
        source.activateAction('reminder-snooze', target);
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

// GNOME Calendar (gnome-calendar-zoom build) sends each event reminder as a notification whose
// "Snooze 10 min" button runs the app action reminder-snooze with (reminder key, when). Here
// that button becomes "Snooze ▾", which opens a choice of times inside the notification, like
// macOS. A choice runs the same app action with its own time; nothing else changes, and every
// other notification is left alone.
import Atk from 'gi://Atk';
import St from 'gi://St';
import * as MessageList from 'resource:///org/gnome/shell/ui/messageList.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {Extension, InjectionManager, gettext as _, ngettext}
    from 'resource:///org/gnome/shell/extensions/extension.js';
import {snooze, snoozeChoices, describeMinutes, moveStep, CUSTOM_STEPS, CUSTOM_START}
    from './snooze.js';

const SNOOZE_ACTION = 'app.reminder-snooze';

// Mirror a shown/hidden state to assistive technology as "expanded".
function setExpanded(button, expanded) {
    if (expanded)
        button.add_accessible_state(Atk.StateType.EXPANDED);
    else
        button.remove_accessible_state(Atk.StateType.EXPANDED);
}

// The reminder behind a notification: its snooze button's label and key, or null.
function reminderOf(notification) {
    const serialized = notification?._serialized;
    if (!serialized)
        return null;

    try {
        const buttons = serialized.deepUnpack().buttons?.deepUnpack() ?? [];
        for (const button of buttons) {
            if (button.action?.unpack() !== SNOOZE_ACTION)
                continue;
            let target = button.target;
            if (target?.get_type_string() === 'v')
                target = target.unpack();
            const [key] = target.deepUnpack();
            return {label: button.label.unpack(), key};
        }
    } catch (e) {
        logError(e, 'calendar-reminders: unexpected notification');
    }
    return null;
}

function choiceButton(label, onClicked, accessibleName = null) {
    const button = new St.Button({
        style_class: 'notification-button',
        x_expand: true,
        can_focus: true,
        label,
        accessible_name: accessibleName ?? label,
    });
    button.connect('clicked', onClicked);
    return button;
}

function buildChoices(message, reminder, action) {
    const CHOICES = snoozeChoices(_, ngettext);
    const box = new St.BoxLayout({
        orientation: 1 /* vertical */,
        x_expand: true,
        style_class: 'calendar-snooze-choices',
    });
    const choose = seconds => {
        snooze(message.notification, reminder.key, seconds).catch(error => {
            logError(error, 'calendar-reminders: could not snooze');
            Main.notifyError(_('Could not snooze reminder'), error.message);
        });
    };

    for (const row of CHOICES) {
        const line = new St.BoxLayout({x_expand: true, style_class: 'calendar-snooze-row'});
        for (const [seconds, label] of row)
            line.add_child(choiceButton(label, () => choose(seconds)));
        if (row === CHOICES[CHOICES.length - 1]) {
            const customButton = choiceButton(_('Custom…'), () => {
                custom.visible = !custom.visible;
                setExpanded(customButton, custom.visible);
            });
            setExpanded(customButton, false);
            line.add_child(customButton);
        }
        box.add_child(line);
    }

    // Custom: − 45 min + Snooze (buttons only: a banner can't count on keyboard focus)
    let step = CUSTOM_START;
    const custom = new St.BoxLayout({x_expand: true, visible: false, style_class: 'calendar-snooze-row'});
    const value = new St.Label({text: describeMinutes(CUSTOM_STEPS[step], _, ngettext), x_expand: true,
        y_align: 2 /* center */, style: 'text-align: center;'});
    const move = delta => {
        step = moveStep(step, delta);
        value.text = describeMinutes(CUSTOM_STEPS[step], _, ngettext);
    };
    custom.add_child(choiceButton('−', () => move(-1), _('Shorter delay')));
    custom.add_child(value);
    custom.add_child(choiceButton('+', () => move(1), _('Longer delay')));
    custom.add_child(choiceButton(_('Snooze'), () => choose(CUSTOM_STEPS[step] * 60)));
    box.add_child(custom);

    return box;
}

export default class CalendarReminders extends Extension {
    enable() {
        this._modifiedMessages = new Map();
        this._injections = new InjectionManager();
        const modifiedMessages = this._modifiedMessages;

        this._injections.overrideMethod(MessageList.NotificationMessage.prototype, '_addAction',
            addAction => function (action) {
                const reminder = reminderOf(this.notification);
                if (!reminder || action.label !== reminder.label) {
                    addAction.call(this, action);
                    return;
                }

                // Same button row the shell builds, with this row and the choices under it.
                if (!this._buttonBox) {
                    this._buttonBox = new St.BoxLayout({
                        x_expand: true,
                        style_class: 'notification-buttons-bin',
                    });
                    this._snoozeArea = new St.BoxLayout({
                        orientation: 1,
                        x_expand: true,
                        style_class: 'calendar-snooze-area',
                    });
                    this._snoozeArea.add_child(this._buttonBox);
                    this.setActionArea(this._snoozeArea);
                    global.focus_manager.add_group(this._snoozeArea);
                }
                this._buttonBox.add_style_class_name('calendar-snooze-row');

                const button = new St.Button({
                    style_class: 'notification-button',
                    x_expand: true,
                    can_focus: true,
                    label: _('Snooze ▾'),
                    accessible_name: _('Snooze'),
                });
                setExpanded(button, false);
                button.connect('clicked', () => {
                    if (!this._snoozeChoices) {
                        this._snoozeChoices = buildChoices(this, reminder, action);
                        if (this._snoozeArea) {
                            this._snoozeArea.add_child(this._snoozeChoices);
                        } else {
                            // The row already existed: put it and the choices together.
                            const area = new St.BoxLayout({
                                orientation: 1,
                                x_expand: true,
                                style_class: 'calendar-snooze-area',
                            });
                            this._actionBin?.set_child(null);
                            area.add_child(this._buttonBox);
                            area.add_child(this._snoozeChoices);
                            this._snoozeArea = area;
                            this.setActionArea(area);
                            global.focus_manager.add_group(area);
                        }
                        setExpanded(button, true);
                        return;
                    }
                    this._snoozeChoices.visible = !this._snoozeChoices.visible;
                    setExpanded(button, this._snoozeChoices.visible);
                });

                this._actions.set(action, button);
                this._buttonBox.insert_child_at_index(button, 0);

                if (!modifiedMessages.has(this)) {
                    const destroyId = this.connect('destroy', () => {
                        modifiedMessages.delete(this);
                    });
                    modifiedMessages.set(this, {
                        action,
                        button,
                        destroyId,
                        originalAddAction: addAction,
                    });
                }
            });
    }

    disable() {
        this._injections?.clear();
        this._injections = null;

        if (this._modifiedMessages) {
            for (const [message, state] of this._modifiedMessages) {
                message.disconnect(state.destroyId);

                if (message._snoozeChoices) {
                    message._snoozeChoices.destroy();
                    message._snoozeChoices = null;
                }

                message._actions?.delete(state.action);
                state.button.destroy();

                if (message._buttonBox)
                    message._buttonBox.remove_style_class_name('calendar-snooze-row');

                if (message._snoozeArea) {
                    global.focus_manager.remove_group(message._snoozeArea);
                    if (message._buttonBox && message._buttonBox.get_parent() === message._snoozeArea)
                        message._snoozeArea.remove_child(message._buttonBox);
                    message._actionBin?.set_child(null);
                    message._snoozeArea.destroy();
                    message._snoozeArea = null;

                    if (message._buttonBox) {
                        if (message._buttonBox.get_n_children() > 0) {
                            message.setActionArea(message._buttonBox);
                        } else {
                            message._buttonBox.destroy();
                            message._buttonBox = null;
                        }
                    }
                }

                state.originalAddAction.call(message, state.action);
            }
            this._modifiedMessages.clear();
            this._modifiedMessages = null;
        }
    }
}

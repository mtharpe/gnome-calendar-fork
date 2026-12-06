// SPDX-License-Identifier: GPL-3.0-or-later
// Developer-only, explicitly user-approved account-setting action.
// Uses the provider's own single toggle/confirmation, then reads it back.
// Never creates a meeting or changes any other account/user setting.
const result = (reason, changed = false, confirmed = false) => JSON.stringify({reason, changed, confirmed});
if (window.dataModel?.featureLevel !== 'user' || window.dataModel.isAdminView !== false ||
    window.dataModel.objectId !== expected.subject)
    return result('identity_mismatch');
const initial = await protocol.calendarPolicyFromSession();
if (initial.copySafe)
    return result(null, false, true);
if (initial.error !== 'calendar_sync_enabled')
    return result(initial.error || 'unsupported');
if (initial.locked)
    return result('admin_locked');
const selector = '#feature-CalendarEventSyncBackToMeeting .zoom-toggle__original';
const deadline = Date.now() + 15000;
let input;
while (!(input = document.querySelector(selector)) && Date.now() < deadline)
    await new Promise(resolve => setTimeout(resolve, 250));
if (!input || input.type !== 'checkbox' || input.checked !== true || input.disabled !== false)
    return result('unsupported');
input.click();
let confirmedDialog = false;
const verifyUntil = Date.now() + 10000;
while (Date.now() < verifyUntil) {
    const state = await protocol.calendarPolicyFromSession();
    if (state.copySafe)
        return result(null, true, true);
    if (!confirmedDialog) {
        const dialogs = [...document.querySelectorAll('[role="dialog"]')]
            .filter(dialog => /bi-?directional sync/i.test(dialog.innerText || ''));
        const buttons = dialogs.flatMap(dialog => [...dialog.querySelectorAll('button')])
            .filter(button => (button.innerText || '').trim() === 'Disable' && !button.disabled);
        if (buttons.length === 1) {
            confirmedDialog = true;
            buttons[0].click();
        }
    }
    await new Promise(resolve => setTimeout(resolve, 500));
}
// Do not click again: the first submission may have applied despite a lost read.
return result('unknown_outcome');

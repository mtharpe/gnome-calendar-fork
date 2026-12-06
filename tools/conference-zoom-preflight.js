// SPDX-License-Identifier: GPL-3.0-or-later
// Developer-only dry run. protocol and expected are local compiled inputs.
// This never clicks Save, sends a POST, or exports the prepared request body.
const deadline = Date.now() + 15000;
while (!document.querySelector('input#topic') && Date.now() < deadline)
    await new Promise(resolve => setTimeout(resolve, 250));
if (window.setData?.model !== 'meeting')
    return JSON.stringify({creationPreflightSupported: false, reason: 'unsupported'});
const prepared = await protocol.preflight(window.dataModel, expected, {
    title: 'GNOME Calendar development preflight', startDate: '2030-12-05',
    startTime: '13:05', duration: 30, timezone: 'UTC', recurring: false,
});
let providerClientAvailable = false;
if (!prepared.error) {
    // The scheduler module and its reviewed request wrapper, found as the
    // provider finds them (#71); nothing in the module is called.
    const found = protocol.schedulerScript(document.querySelectorAll('script[src]'), expected.module);
    if (!found.error) {
        try {
            providerClientAvailable = !(await protocol.schedulerClient(await loadClient(found.src), expected.module)).error;
        } catch (_) {
            // A changed/missing provider build must remain unavailable.
        }
    }
}
return JSON.stringify({
    creationPreflightSupported: !prepared.error && providerClientAvailable,
    providerClientAvailable,
    identityMatches: window.dataModel?.userId === expected.subject,
    reason: prepared.error || (providerClientAvailable ? null : 'unsupported'),
    reasonDetail: prepared.detail || (!prepared.error && !providerClientAvailable ? 'provider_client' : null),
    explicitHostConfirmed: prepared.payload?.scheduleFor?.value === expected.subject,
    requiresAdminChange: prepared.error === 'calendar_sync_enabled' && prepared.locked === true,
});
